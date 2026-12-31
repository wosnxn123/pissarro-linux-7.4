# SPDX-License-Identifier: GPL-2.0-only
"""Exercise stock Android 13 init with and without the original system partitions."""
import os
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from ram import copy_identity
from stock_ota import EARLY_EXT4, LOGICAL, MIB, RESCUE_UUID, UFS_SECTOR, prepare


class StockBoot:
    """Track first stage, policy handoff and actual second-stage coldboot."""

    def __init__(self):
        self.luns = {}
        self.lu2_partitions = set()
        self.metadata_checked = False
        self.metadata = False
        self.avb = False
        self.policy = False
        self.second = False
        self.coldboot = False
        self.cgroups = False
        self.verified = set()
        self.missing = {"/" + name if name != "mi_ext" else "/mnt/vendor/mi_ext" for name in LOGICAL}
        self.managers = {"servicemanager", "hwservicemanager", "vndservicemanager"}
        self.exec_pending = {"/vendor/bin/chipinfo", "/system/bin/fsverity_init --load-verified-keys",
                             "/system/bin/vdc checkpoint markBootAttempt"}
        self.contexts = {"binder", "hwbinder", "vndbinder"}
        self.early = set(EARLY_EXT4.values())
        self.overlays = {"/product/app", "/product/lib64", "/system/framework", "/system/lib64"}
        self.swap = False
        self.rescue = False
        self.userdata_probe = False
        self.mount_fstab = False

    def accept(self, line):
        # SCSI assigns disk letters asynchronously. Resolve the user LU by
        # its address, then require the stock fs_mgr to use that disk, not
        # just a successful mount from a similarly named virtual partition.
        if not self.metadata:
            disk = re.search(r"sd \d+:0:0:([012]): \[(sd[a-z]+)\] \d+ (\d+)-byte logical blocks:", line)
            if disk:
                if int(disk[3]) != UFS_SECTOR:
                    raise RuntimeError(f"Unexpected UFS geometry: {line}")
                self.luns[int(disk[1])] = disk[2]
            user = self.luns.get(2)
            if user and f" {user}: " in line:
                self.lu2_partitions.update(line.split(f" {user}: ", 1)[1].split())
            if user and line.rstrip().endswith(f"Running /system/bin/e2fsck on /dev/block/{user}13"):
                self.metadata_checked = True
            if "__mount(source=/dev/block/by-name/metadata,target=/metadata,type=ext4)=0: Success" in line:
                if (len(set(self.luns.values())) != 3 or not self.metadata_checked or
                        not {f"{user}{n}" for n in (13, 32, 61, 74)} <= self.lu2_partitions):
                    raise RuntimeError(f"Xiaomi first stage did not mount UFS LU2 metadata: {vars(self)}")
                print(f"Xiaomi first stage: 3 UFS LUs, 4 KiB GPT on {user}, metadata #13 checked and mounted")
                self.metadata = True
        if "Returning avb_handle with status: Success" in line:
            self.avb = True
        if self.avb and "Built verity table:" in line and "restart_on_corruption" in line:
            match = re.search(r"Built verity table: '1 (/dev/block/dm-\d+) ", line)
            if match:
                self.verified.add(match[1])
        mount = re.search(r"__mount\(source=/dev/block/dm-\d+,target=([^,]+),type=ext4\)=0: Success", line)
        if mount:
            self.missing.discard(mount[1])
        if "init: Loading SELinux policy" in line:
            if not self.metadata or self.missing or len(self.verified) != len(LOGICAL):
                raise RuntimeError(f"Stock metadata mounted: {self.metadata}, missing mounts: {self.missing}, "
                                   f"verity tables: {self.verified}")
            self.policy = True
        if self.policy and "init: init second stage started!" in line:
            self.second = True
        if self.second:
            if "init: processing action (SetupCgroups)" in line:
                self.cgroups = True
            if "ueventd: Coldboot took " in line:
                self.coldboot = True
            match = re.search(r"init: starting service '([^']+)'", line)
            if match:
                self.managers.discard(match[1])
            result = re.search(r"init: Service 'exec \d+ \(([^)]+)\)' \(pid \d+\) exited with status (\d+)", line)
            if result and result[1] in self.exec_pending:
                if result[2] != "0":
                    raise RuntimeError(f"Stock boot helper failed: {line}")
                self.exec_pending.remove(result[1])
            # A start request precedes exec(), arguments and SELinux checks.
            # Only successful registrations in the Binder driver count.
            event = re.search(r"binder_context_manager: context=(binder|hwbinder|vndbinder) registered=([01])", line)
            if event:
                if event[2] == "0":
                    raise RuntimeError(f"Lost Binder context manager for {event[1]}")
                self.contexts.discard(event[1])
            early = re.search(r"__mount\(source=/dev/block/[^,]+,target=([^,]+),type=ext4\)=0: Success", line)
            if early:
                self.early.discard(early[1])
            overlay = re.search(r"__mount\(source=overlay,target=([^,]+),type=overlay\)=0: Success", line)
            if overlay:
                self.overlays.discard(overlay[1])
            if re.search(r"Adding [1-9]\d*k swap on /dev/block/zram0\.", line):
                self.swap = True
            # This direct init mount isn't logged by fs_mgr. Match the actual
            # ext4 volume after swap, not fs_mgr's earlier temporary fsck mount.
            if self.swap and f": mounted filesystem {RESCUE_UUID} r/w " in line:
                self.rescue = True
            # Stop at the real fs_mgr request. There is no MT6877 secure
            # world in virt and a request to vold does not mean decryption.
            if self.rescue and "Invalid f2fs superblock on '/dev/block/by-name/userdata'" in line:
                self.userdata_probe = True
            if self.userdata_probe and "Calling: /system/bin/vdc cryptfs mountFstab /dev/block/by-name/userdata /data" in line:
                self.mount_fstab = True
        return (self.coldboot and self.cgroups and not self.managers and not self.contexts and
                not self.exec_pending and not self.early and not self.overlays and
                self.swap and self.rescue and self.mount_fstab)


def boot(root, uri=None):
    # Android writes first-stage diagnostics to /dev/kmsg; the default burst
    # limit loses the actual failure after fsck. These flags are VM-only.
    args = ("console=ttyAMA0 ignore_loglevel printk.devkmsg=on panic=1 panic_on_warn=1 oops=panic bootopt=64S3,32N2,64N2 "
            "buildvariant=user androidboot.hardware=mt6877 androidboot.slot_suffix=_a "
            "androidboot.force_normal_boot=1")
    cmd = ["timeout", "600" if uri else "60", "qemu-system-aarch64", "-machine", "virt,gic-version=3",
           # Stock init assigns threads to CPU sets 0-7, 4-7, and 0-5.
           "-cpu", os.environ["QEMU_CPU"], "-smp", "8" if uri else "2", "-m", "2048", "-display", "none", "-monitor", "none",
           "-serial", "stdio", "-no-reboot", "-nic", "none", "-kernel", root / "repacked/kernel",
           "-initrd", root / "repacked/ramdisk"]
    if uri:
        # Only the final LU has a GPT. Keep the two small boot LUs empty,
        # and give all writes to the authenticated OTA disk a private COW layer.
        cmd += ["-device", "ufs,id=ufs0,serial=ci"]
        for lu, size in enumerate((4, 8)):
            image = root / f"lu{lu}"
            with image.open("wb") as f:
                f.truncate(size * MIB)
            cmd += ["-drive", f"file={image},format=raw,if=none,id=lu{lu}",
                    "-device", f"ufs-lu,bus=ufs0,drive=lu{lu},lun={lu}"]
        cmd += ["-drive", f"file={uri},format=raw,if=none,id=stock",
                "-device", "ufs-lu,bus=ufs0,drive=stock,lun=2"]
        # The controller differs, but use the same /aliases/bootdevice path
        # as the phone. Never replace Xiaomi's init scripts or ueventd rules.
        dtb = root / "virt.dtb"
        subprocess.run(["qemu-system-aarch64", "-machine", f"virt,gic-version=3,dumpdtb={dtb}",
                        "-cpu", os.environ["QEMU_CPU"], "-smp", "8", "-m", "2048", "-display", "none", "-nic", "none"],
                       check=True, timeout=15)
        copy_identity(dtb)
        # Android walks from each SCSI disk to its first platform parent.
        # On virt that is the PCI host bridge, not the UFS PCI function.
        nodes = subprocess.check_output(["fdtget", "-l", dtb, "/"], text=True).splitlines()
        bridge, = [node for node in nodes if node.startswith("pcie@")]
        subprocess.run(["fdtput", "-p", "-t", "s", dtb, "/aliases", "bootdevice", "/" + bridge], check=True)
        cmd += ["-dtb", dtb]
        args += " androidboot.tee_type=2 androidboot.veritymode=enforcing " + os.environ["OTA_AVB"]
        # Android manages tracefs itself. Use the Binder driver's optional
        # context-manager log bit (15) in addition to its normal mask (7).
        args += " binder.debug_mask=0x8007"
    args += " androidboot.boot_devices=bootdevice,soc/11230000.mmc,11230000.mmc,soc/11270000.ufshci,11270000.ufshci"
    cmd += ["-device", "virtio-rng-device", "-append", args]
    started = False
    warning = False
    stock = StockBoot() if uri else None
    log = Path("work/logs") / ("stock-system.log" if uri else "stock-init.log")
    with log.open("w") as output, subprocess.Popen(
            cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace") as vm:
        try:
            assert vm.stdout is not None
            for line in vm.stdout:
                print(line, end="")
                output.write(line)
                # Keep the complete backtrace on warnings, not just the first line.
                if "WARNING: " in line:
                    warning = True
                if warning:
                    continue
                if any(error in line for error in ("Kernel panic", "BUG: ", "Oops:",
                                                   "First stage mount skipped", "init: Failed to mount required",
                                                   "Failed to verify vbmeta digest", "Top-level vbmeta is disabled",
                                                   "avb_slot_verify failed", "dm-verity device corrupted",
                                                   "Failed to find .fs-verity keyring id", "Failed to setup cgroups",
                                                   "Failed to setup freezer cgroup", "lchown() failed for /sys/fs/cgroup/.",
                                                   "Optional schedtune cgroup controller is not mounted",
                                                   "Failed to setup schedtune cgroup", 'comm="kdevtmpfs"',
                                                   "Unable to open zram conf", "fs_mgr_swapon_all() failed",
                                                   "is wiped and /data", "vdc cryptfs encryptFstab",
                                                   "Failed to open /proc/bootprof", "Failed to write /proc/bootprof",
                                                   "/dev/block/bootdevice/by-name/rescue: Can't lookup blockdev",
                                                   "Math result not representable", "cpu.uclamp.latency_sensitive': open() failed",
                                                   "Failed to initialize property area", "SetupMountNamespaces failed")):
                    raise RuntimeError("Stock normal boot failed")
                if "and failed:" in line and re.search(r"'write /dev/blkio/(background/)?blkio\.(weight|bfq\.weight|group_idle) ", line):
                    raise RuntimeError("Stock init failed to apply blkio scheduling policy")
                if "u:r:hal_bootctl_default:s0" in line and "tcontext=u:object_r:unlabeled:s0" in line:
                    raise RuntimeError("Boot HAL encountered an unlabeled filesystem")
                if "init first stage started!" in line:
                    started = True
                if stock:
                    if stock.accept(line) and started:
                        print("Stock Android 13: AVB, five verity tables and mounts, SELinux policy, "
                              "second-stage init, ueventd coldboot, three registered Binder context managers, "
                              "chipinfo, vdc checkpoint markBootAttempt and fsverity_init exited 0, "
                              "Xiaomi overlays, five vendor ext4 mounts, "
                              "ZRAM swap, rescue and the late-fs "
                              "vdc mountFstab request for LU2 #74 (no Keymaster or /data unlock).")
                        return
                else:
                    marker = "partition(s) not found in /sys, waiting for their uevent(s): "
                    if started and marker in line:
                        pending = set(line.split(marker, 1)[1].strip().split(", "))
                        if not {"super", "metadata", "boot_a", "vbmeta_a", "vbmeta_system_a", "vbmeta_vendor_a"} <= pending:
                            raise RuntimeError(f"Unexpected first-stage fstab or slot: {pending}")
                        print("Stock init reached the normal first-stage partition wait without storage.")
                        return
            if warning:
                raise RuntimeError("Kernel warning on stock boot; see the trace above")
            progress = vars(stock) if stock else {"first_stage": started}
            raise RuntimeError(f"Stock init did not reach the required boot stage: {progress}")
        finally:
            vm.terminate()


if __name__ == "__main__":
    if os.environ.get("GITHUB_ACTIONS") != "true":
        raise SystemExit("Use GitHub Actions")
    if len(sys.argv) == 2:
        boot(Path(os.environ["OTA_WORK"]), sys.argv[1])
    else:
        with TemporaryDirectory(dir="work") as tmp:
            root = Path(tmp).resolve()
            os.environ["OTA_WORK"] = str(root)
            os.environ["OTA_AVB"] = prepare(root)
            boot(root)
            subprocess.run(["nbdkit", "-U", "-", "--filter=cow", "python", "ci/ota_nbd.py",
                            "--run", '/usr/bin/python3 -u ci/stock_init.py "$uri"'], check=True)
