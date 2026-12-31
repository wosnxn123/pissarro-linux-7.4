// SPDX-License-Identifier: GPL-2.0-only
/* Only loaded on virt, after cpufreq-dt registers two synthetic OPP tables. */
#include <linux/energy_model.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <trace/events/sched.h>

static unsigned long candidates;
module_param(candidates, ulong, 0444);

static void evaluated(void *data, struct task_struct *p, int dst, unsigned long energy,
		      unsigned long util, unsigned long busy_time)
{
	if (dst >= 0 && dst < 2 && energy && !strcmp(p->comm, "freqtimes"))
		set_bit(dst, &candidates);
}

static bool domain_ok(unsigned int cpu)
{
	struct em_perf_domain *pd = em_cpu_get(cpu);
	struct em_perf_state *table;
	unsigned long low, high;

	if (!pd || em_pd_nr_perf_states(pd) != 2 ||
	    !cpumask_equal(em_span_cpus(pd), cpumask_of(cpu)))
		return false;
	guard(rcu)();
	table = em_perf_state_from_pd(pd);
	if (table[0].power != (cpu ? 300000 : 40000) ||
	    table[1].power != (cpu ? 900000 : 100000))
		return false;
	low = em_cpu_energy(pd, 1024, 32, table[0].performance);
	high = em_cpu_energy(pd, 1024, 32, table[1].performance);
	return low && low < high;
}

/* Isolate the policy-column lookup, not the cost of a whole accounting
 * tick. Use the phone's six-plus-two masks even on the two-vCPU guest.
 */
#define SAMPLES 32768
struct sample {
	unsigned long mask;
	unsigned int base, other;
};

static noinline u64 lookup_batch(const struct sample *cases, bool dense, unsigned int *sum)
{
	u64 start = ktime_get_ns();
	unsigned int total = 0;

	for (unsigned int i = 0; i < SAMPLES; i++) {
		const struct sample *s = &cases[i & 7];

		barrier();
		total += dense ? s->base + s->other : find_nth_bit(&s->mask, 8, s->other);
	}
	*sum = total;
	return ktime_get_ns() - start;
}

static int bench_columns(void)
{
	struct sample cases[8];
	unsigned int old_sum, new_sum;
	u64 old_ns = U64_MAX, new_ns = U64_MAX;

	for (unsigned int i = 0; i < 8; i++) {
		cases[i].mask = i < 6 ? 0x3f : 0xc0;
		cases[i].base = i < 6 ? 0 : 6;
		cases[i].other = i - cases[i].base;
	}
	for (unsigned int i = 0; i < 5; i++) {
		u64 old = lookup_batch(cases, false, &old_sum);
		u64 new = lookup_batch(cases, true, &new_sum);

		if (new_sum != old_sum || new_sum != 28 * (SAMPLES / 8))
			return -EINVAL;
		old_ns = min(old_ns, old);
		new_ns = min(new_ns, new);
	}
	pr_info("BatteryStats column lookup: %u samples, best of 5, nth-bit %llu ns, dense %llu ns (virt only)\n",
		SAMPLES, old_ns, new_ns);
	return 0;
}

static int __init sched_energy_init(void)
{
	if (!domain_ok(0) || !domain_ok(1)) {
		pr_err("EAS: missing or incorrect two-state energy domains\n");
		return -EINVAL;
	}
	if (bench_columns())
		return -EINVAL;
	return register_trace_sched_compute_energy_tp(evaluated, NULL);
}

static void __exit sched_energy_exit(void)
{
	unregister_trace_sched_compute_energy_tp(evaluated, NULL);
	tracepoint_synchronize_unregister();
}
module_init(sched_energy_init);
module_exit(sched_energy_exit);
MODULE_LICENSE("GPL");
