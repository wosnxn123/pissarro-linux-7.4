// SPDX-License-Identifier: GPL-2.0-only
/* Microtrust uTOS 400 switch and callback transport for MT6877.
 * Wire format and boot order: Rely tz_driver/{teei_client_main,irq_register,
 * notify_queue,backward_driver,fdrv}.c, Copyright (c) 2015-2019 MICROTRUST.
 *
 * One CPU-affine worker owns all ring indices, firmware entries and pending
 * calls. uTOS echoes an opaque block_p; never dereference it as a Linux
 * address. The daemon runs on a separate path and can issue concurrent GP
 * requests while servicing an RPMB or image load callback.
 */
#include <linux/completion.h>
#include <linux/cpu.h>
#include <linux/cpuhotplug.h>
#include <linux/delay.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>
#include <asm/cputype.h>
#include <pissarro_utos.h>
#include <utos_protocol.h>
#include <utdriver_macro.h>
#include <utdriver_irq.h>
#include <nt_smc_call.h>
#include <teei_client_main.h>
#include <teei_keymaster.h>
#include <teei_cancel_cmd.h>
#include <teei_id.h>
#include <backward_driver.h>
#include <fdrv.h>
#include "teei_fp/fp_func.h"

#define UT_TLOG_BYTES (64 * PAGE_SIZE)
#define UT_TIMEOUT (60 * HZ)
#define UT_PREFERRED_CPU 7

struct utos_ring {
	struct NQ_head head;
	struct NQ_entry data[BLOCK_MAX_COUNT];
};
static_assert(sizeof(struct utos_ring) == NQ_SIZE);

enum { UT_OUT, UT_IN, UT_REPLY, UT_RINGS };
struct utos_request {
	struct kthread_work work;
	struct completion done;
	struct NQ_entry msg;
	u32 smc;
	int error;
};

struct utos_callback {
	struct kthread_work handle;
	struct kthread_work reply;
	struct NQ_entry msg;
	int error;
};

static struct kthread_worker *switcher, *callbacks;
static DECLARE_COMPLETION(capi_started);
static struct reserved_mem *pool;
static struct utos_ring *ring;
static unsigned int read_index, next_cookie, sequence[UT_RINGS];
static struct utos_request *pending[BLOCK_MAX_COUNT];
static struct utos_request *boot_request;
static unsigned int bound_cpu;
static LIST_HEAD(forward_drivers);
static struct teei_fdrv cancel = { .buff_size = CANCEL_BUFF_SIZE, .call_type = CANCEL_SYS_NO };
unsigned long boot_vfs_addr;
unsigned long boot_soter_flag = END_STATUS;
unsigned long cancel_message_buff;
unsigned char *daulOS_VFS_share_mem;
unsigned char *vfs_flush_address;
struct service_handler vfs_handler = { .size = VFS_SIZE, .sysno = VFS_SYS_NO };

/* Only the switch thread calls finish() and abort_calls(). After complete()
 * a caller can immediately release the request and all its private storage.
 */
static void finish(struct utos_request **slot, int error)
{
	struct utos_request *req = *slot;

	*slot = NULL;
	req->error = error;
	complete(&req->done);
}

static void fail_firmware(void)
{
	WRITE_ONCE(soter_error_flag, 1);
	complete_all(&capi_started);
	complete(&boot_decryto_lock);
	wake_up(&__fp_open_wq);
	wake_up(&__wait_spi_wq);
}

int utos_wait_capi(void)
{
	long ret = wait_for_completion_interruptible_timeout(&capi_started, 120 * HZ);

	if (ret <= 0)
		return ret ?: -ETIMEDOUT;
	return READ_ONCE(soter_error_flag) ? -EIO : 0;
}

static void abort_calls(int error)
{
	fail_firmware();
	if (boot_request)
		finish(&boot_request, error);
	for (unsigned int i = 0; i < ARRAY_SIZE(pending); i++)
		if (pending[i])
			finish(&pending[i], error);
}

static int put_entry(int which, struct NQ_entry *msg)
{
	struct utos_ring *q = &ring[which];
	u64 pos = READ_ONCE(q->head.put_index);

	if (pos >= BLOCK_MAX_COUNT || READ_ONCE(q->head.max_count) != BLOCK_MAX_COUNT)
		return -EPROTO;
	msg->param[3] = msg->block_p;
	msg->param[4] = sequence[which];
	sequence[which] = (sequence[which] + 1) % 10000;
	q->data[pos] = *msg;
	smp_store_release(&q->head.put_index, (pos + 1) % BLOCK_MAX_COUNT);
	dsb(sy);
	teei_secure_call(N_ADD_TRIGGER_IRQ_COUNT, 0, 0, 0);
	return 0;
}

static int get_entry(struct NQ_entry *msg)
{
	struct utos_ring *q;
	u64 pos;

	if (!ring)
		return -EPROTO;
	q = &ring[UT_IN];
	pos = smp_load_acquire(&q->head.put_index);
	if (pos >= BLOCK_MAX_COUNT || pos == read_index ||
	    READ_ONCE(q->head.max_count) != BLOCK_MAX_COUNT)
		return -EPROTO;
	*msg = q->data[read_index];
	read_index = (read_index + 1) % BLOCK_MAX_COUNT;
	return 0;
}

static void invoke(u32 call, u64 arg0, u64 arg1);

static void reply_work(struct kthread_work *work)
{
	struct utos_callback *cb = container_of(work, struct utos_callback, reply);

	if (cb->error) {
		abort_calls(cb->error);
	} else if (!READ_ONCE(soter_error_flag)) {
		if (!cb->msg.cmd_ID)
			invoke(N_ACK_T_LOAD_IMG, 0, 0);
		else if (put_entry(UT_REPLY, &cb->msg))
			abort_calls(-EPROTO);
		else
			invoke(N_INVOKE_T_NQ, 0, 0);
	}
	kfree(cb);
}

static void callback_work(struct kthread_work *work)
{
	struct utos_callback *cb = container_of(work, struct utos_callback, handle);
	struct NQ_entry *msg = &cb->msg;
	struct timespec64 ts;
	unsigned long buf;

	if (READ_ONCE(soter_error_flag)) {
		kfree(cb);
		return;
	}
	if (msg->cmd_ID && msg->sub_cmd_ID == REETIME_SYS_NO) {
		if (msg->param[0] == 1)
			ktime_get_boottime_ts64(&ts);
		else
			ktime_get_real_ts64(&ts);
		msg->param[1] = ts.tv_sec;
		msg->param[2] = ts.tv_nsec / NSEC_PER_USEC;
	} else {
		buf = msg->cmd_ID ? (unsigned long)vfs_handler.param_buf : boot_vfs_addr;
		if (!buf) {
			cb->error = -EPROTO;
		} else {
			Invalidate_Dcache_By_Area(buf, buf + VFS_SIZE);
			WRITE_ONCE(daulOS_VFS_share_mem, (u8 *)buf);
			cb->error = notify_vfs_handle();
			if (!cb->error)
				cb->error = wait_for_vfs_done();
			WRITE_ONCE(daulOS_VFS_share_mem, NULL);
		}
		memset(msg->param, 0, sizeof(msg->param));
	}
	kthread_queue_work(switcher, &cb->reply);
}

static int callback(const struct NQ_entry *msg)
{
	struct utos_callback *cb;

	if (msg && msg->sub_cmd_ID != VFS_SYS_NO && msg->sub_cmd_ID != REETIME_SYS_NO)
		return -EPROTO;
	cb = kzalloc(sizeof(*cb), GFP_KERNEL);
	if (!cb)
		return -ENOMEM;
	if (msg)
		cb->msg = *msg;
	kthread_init_work(&cb->handle, callback_work);
	kthread_init_work(&cb->reply, reply_work);
	kthread_queue_work(callbacks, &cb->handle);
	return 0;
}

/* 1 means uTOS yielded and must be re-entered with NT_SCHED_T. */
static int handle_event(u32 irq)
{
	struct utos_request **slot;
	struct NQ_entry msg;

	switch (irq) {
	case BOOT_IRQ:
		if (!boot_request)
			return -EPROTO;
		finish(&boot_request, 0);
		return 0;
	case LOAD_IMG_IRQ:
		if (!boot_request || boot_request->smc != (u32)N_INIT_T_BOOT_STAGE1)
			return -EPROTO;
		return callback(NULL);
	case SCHED_IRQ:
		return 1;
	case SWITCH_IRQ:
		if (get_entry(&msg))
			return -EPROTO;
		if (msg.cmd_ID == TEEI_SCHED_CALL)
			return 1;
		if (msg.cmd_ID == TEEI_BDRV_CALL)
			return callback(&msg);
		slot = &pending[msg.block_p % BLOCK_MAX_COUNT];
		if (!*slot || (*slot)->msg.block_p != msg.block_p ||
		    (*slot)->msg.cmd_ID != msg.cmd_ID)
			return -EPROTO;
		finish(slot, 0);
		return 0;
	case SOTER_ERROR_IRQ:
		return -EIO;
	default:
		return -EPROTO;
	}
}

static void invoke(u32 call, u64 arg0, u64 arg1)
{
	unsigned long until = jiffies + UT_TIMEOUT;
	u32 status = teei_secure_call(call, arg0, arg1, 0);
	int ret;

	for (;;) {
		if (status == SMC_CALL_RTC_UNKNOWN_FUN || status == SMC_CALL_RTC_MONITOR_NOT_READY) {
			abort_calls(-ENODEV);
			return;
		}
		if (status != SMC_CALL_INTERRUPTED_IRQ) {
			ret = handle_event(teei_secure_call(N_GET_NON_IRQ_NUM, 0, 0, 0));
			if (ret < 0)
				abort_calls(ret);
			if (ret <= 0)
				return;
		}
		if (time_after(jiffies, until)) {
			abort_calls(-ETIMEDOUT);
			return;
		}
		cond_resched();
		status = teei_secure_call(NT_SCHED_T, 0, 0, 0);
	}
}

static void submit_work(struct kthread_work *work)
{
	struct utos_request *req = container_of(work, struct utos_request, work);
	struct NQ_entry *msg = &req->msg;

	if (READ_ONCE(soter_error_flag)) {
		finish(&req, -EIO);
		return;
	}
	if (req->smc != (u32)N_INVOKE_T_NQ) {
		boot_request = req;
		invoke(req->smc, msg->param[0], msg->param[1]);
		return;
	}
	/* Keep one entry free: equal get and put indices mean empty. */
	for (unsigned int i = 0; i < BLOCK_MAX_COUNT; i++) {
		unsigned int slot;

		if (!++next_cookie)
			next_cookie++;
		slot = next_cookie % BLOCK_MAX_COUNT;
		if (slot == 0 || pending[slot])
			continue;
		pending[slot] = req;
		msg->block_p = next_cookie;
		if (put_entry(UT_OUT, msg))
			abort_calls(-EPROTO);
		else
			invoke(N_INVOKE_T_NQ, 0, 0);
		return;
	}
	finish(&req, -EBUSY);
}

static void expire_request(struct kthread_work *work)
{
	struct utos_request *req = container_of(work, struct utos_request, work);

	if (!completion_done(&req->done))
		abort_calls(-ETIMEDOUT);
}

static int transact(u32 smc, u32 cmd, u64 sub, u64 arg0, u64 arg1)
{
	struct utos_request req = {
		.smc = smc,
		.msg = { .cmd_ID = cmd, .sub_cmd_ID = sub, .param = { arg0, arg1 } },
	};

	if (READ_ONCE(soter_error_flag))
		return -EIO;
	init_completion(&req.done);
	kthread_init_work(&req.work, submit_work);
	kthread_queue_work(switcher, &req.work);
	if (!wait_for_completion_timeout(&req.done, UT_TIMEOUT)) {
		/* Never leave a pointer to a timed-out stack object in the ring. */
		kthread_flush_work(&req.work);
		kthread_init_work(&req.work, expire_request);
		kthread_queue_work(switcher, &req.work);
		kthread_flush_work(&req.work);
	}
	return req.error;
}

int teei_forward_call(unsigned long long cmd, unsigned long long addr, unsigned long long size)
{
	if (!pool || !ring || !utos_contains(pool->base, pool->size, addr, size))
		return -EINVAL;
	return transact(N_INVOKE_T_NQ, NEW_CAPI_CALL, cmd, addr, size);
}

static void *exchange_alloc(size_t size)
{
	unsigned long addr = __get_free_pages(GFP_KERNEL | GFP_DMA | __GFP_ZERO, get_order(size));

	if (!addr)
		return NULL;
	/* The boot SMCs carry a 32-bit physical address. */
	if (virt_to_phys((void *)addr) > U32_MAX - (size - 1)) {
		free_pages(addr, get_order(size));
		return NULL;
	}
	dcache_clean_inval_poc(addr, addr + size);
	return (void *)addr;
}

void register_fdrv(struct teei_fdrv *drv)
{
	list_add_tail(&drv->list, &forward_drivers);
}

int create_fdrv(struct teei_fdrv *drv)
{
	if (drv->buff_size <= 0 || drv->buff_size > VDRV_MAX_SIZE)
		return -EINVAL;
	drv->buf = exchange_alloc(drv->buff_size);
	if (!drv->buf)
		return -ENOMEM;
	return transact(N_INVOKE_T_NQ, TEEI_CREAT_FDRV, drv->call_type,
			virt_to_phys(drv->buf), drv->buff_size);
}

int fdrv_notify(struct teei_fdrv *drv)
{
	if (!READ_ONCE(teei_capi_ready) || !drv->buf)
		return -ENODEV;
	return transact(N_INVOKE_T_NQ, TEEI_FDRV_CALL, drv->call_type, drv->buff_size, 0);
}

int send_cancel_command(unsigned long size)
{
	if (!cancel_message_buff || size > CANCEL_BUFF_SIZE)
		return -EINVAL;
	return transact(N_INVOKE_T_NQ, TEEI_FDRV_CALL, CANCEL_SYS_NO, size, 0);
}

int teei_set_switch_pri(unsigned long policy)
{
	if (policy != 1 && policy != 2)
		return -EINVAL;
	if (!READ_ONCE(teei_capi_ready))
		return -ENODEV;
	set_user_nice(switcher->task, policy == 1 ? MIN_NICE : 0);
	return 0;
}

/* N_SWITCH_CORE takes the vendor's MPIDR-format CPU identifiers. */
static u32 utos_cpu(unsigned int cpu)
{
	if (read_cpuid_mpidr() & MPIDR_MT_BITMASK)
		return 0x81000000 | (cpu << 8);
	return (cpu / 4 << 8) | (cpu % 4);
}

struct utos_move {
	struct kthread_work work;
	unsigned int cpu;
	int error;
};

static void move_work(struct kthread_work *work)
{
	struct utos_move *move = container_of(work, struct utos_move, work);
	u32 status;

	move->error = set_cpus_allowed_ptr(current, cpumask_of(move->cpu));
	if (move->error || move->cpu == bound_cpu)
		return;
	status = teei_secure_call(N_SWITCH_CORE, utos_cpu(move->cpu), utos_cpu(bound_cpu), 0);
	if (status == SMC_CALL_RTC_UNKNOWN_FUN || status == SMC_CALL_RTC_MONITOR_NOT_READY) {
		abort_calls(-EIO);
		move->error = -EIO;
		return;
	}
	bound_cpu = move->cpu;
}

static int move_to(unsigned int cpu)
{
	struct utos_move move = { .cpu = cpu };

	if (cpu >= nr_cpu_ids)
		return -EBUSY;
	kthread_init_work(&move.work, move_work);
	kthread_queue_work(switcher, &move.work);
	kthread_flush_work(&move.work);
	return move.error;
}

static int utos_cpu_up(unsigned int cpu)
{
	if (cpu == UT_PREFERRED_CPU && !READ_ONCE(soter_error_flag))
		return move_to(cpu);
	return 0;
}

static int utos_cpu_down(unsigned int cpu)
{
	if (cpu == bound_cpu && !READ_ONCE(soter_error_flag))
		return move_to(cpumask_any_but(cpu_online_mask, cpu));
	return 0;
}

static int init_workers(void)
{
	int ret, state;

	switcher = kthread_run_worker(0, "teei_switch_thread");
	if (IS_ERR(switcher))
		return PTR_ERR(switcher);
	callbacks = kthread_run_worker(0, "teei_bdrv_thread");
	if (IS_ERR(callbacks)) {
		ret = PTR_ERR(callbacks);
		goto stop;
	}
	cpus_read_lock();
	state = cpuhp_setup_state_nocalls_cpuslocked(CPUHP_AP_ONLINE_DYN, "tee/utos:online",
						    utos_cpu_up, utos_cpu_down);
	ret = state;
	if (state >= 0) {
		ret = move_to(cpu_online(UT_PREFERRED_CPU) ? UT_PREFERRED_CPU :
			      cpumask_first(cpu_online_mask));
		if (ret)
			cpuhp_remove_state_nocalls_cpuslocked(state);
	}
	cpus_read_unlock();
	if (!ret)
		return 0;
	kthread_destroy_worker(callbacks);
stop:
	kthread_destroy_worker(switcher);
	return ret;
}

static int boot_firmware(void)
{
	struct utos_ring *queues;
	struct teei_fdrv *drv;
	void *tlog, *vfs;
	int ret;

	vfs = exchange_alloc(VFS_SIZE);
	if (!vfs)
		return -ENOMEM;
	tlog = exchange_alloc(UT_TLOG_BYTES);
	if (!tlog) {
		free_pages((unsigned long)vfs, get_order(VFS_SIZE));
		return -ENOMEM;
	}
	/* After handoff, memory visible to the firmware must not be returned
	 * to Linux on an ambiguous failure. Only stage one's VFS is transient.
	 */
	boot_vfs_addr = (unsigned long)vfs;
	boot_soter_flag = START_STATUS;
	ret = transact(N_INIT_T_BOOT_STAGE1, 0, 0, virt_to_phys(vfs), virt_to_phys(tlog));
	if (ret)
		return ret;
	kthread_flush_worker(callbacks);
	boot_soter_flag = END_STATUS;
	boot_vfs_addr = 0;
	memzero_explicit(vfs, VFS_SIZE);
	free_pages((unsigned long)vfs, get_order(VFS_SIZE));

	queues = exchange_alloc(UT_RINGS * NQ_SIZE);
	if (!queues)
		return -ENOMEM;
	ret = transact(N_INIT_T_FC_BUF, 0, 0, virt_to_phys(queues), UT_RINGS * NQ_SIZE);
	if (ret)
		return ret;
	memset(queues, 0, UT_RINGS * NQ_SIZE);
	for (unsigned int i = 0; i < UT_RINGS; i++) {
		queues[i].head.nq_type = i == UT_REPLY ? 3 : i;
		queues[i].head.max_count = BLOCK_MAX_COUNT;
	}
	ring = queues;
	register_fdrv(&cancel);
	list_for_each_entry(drv, &forward_drivers, list) {
		ret = create_fdrv(drv);
		if (ret)
			return ret;
	}
	cancel_message_buff = (unsigned long)cancel.buf;
	vfs_handler.param_buf = exchange_alloc(VFS_SIZE);
	if (!vfs_handler.param_buf)
		return -ENOMEM;
	vfs_flush_address = vfs_handler.param_buf;
	ret = transact(N_INVOKE_T_NQ, TEEI_CREAT_BDRV, VFS_SYS_NO,
			virt_to_phys(vfs_handler.param_buf), VFS_SIZE);
	if (ret)
		return ret;
	ret = teei_new_capi_init();
	if (ret)
		return ret;
	WRITE_ONCE(teei_capi_ready, 1);
	up(&keymaster_api_lock);
	complete_all(&capi_started);
	/* Stock userspace releases this after the first Keymaster phase. */
	if (!wait_for_completion_timeout(&boot_decryto_lock, 120 * HZ))
		return -ETIMEDOUT;
	ret = transact(N_INVOKE_T_NQ, TEEI_LOAD_TEE, 0, 0, 0);
	if (!ret) {
		WRITE_ONCE(teei_config_flag, 1);
		wake_up(&__fp_open_wq);
	}
	return ret;
}

int utos_start(void)
{
	struct device_node *np;
	int ret;

	if (!pissarro_utos_enabled())
		return -ENODEV;
	np = of_find_node_by_path("/reserved-memory/soter-shared-mem");
	if (!np)
		return -ENODEV;
	pool = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!pool || !utos_valid_pool(pool->base, pool->size))
		return -ENODEV;
	ret = init_workers();
	if (!ret)
		ret = boot_firmware();
	if (ret)
		fail_firmware();
	return ret;
}
