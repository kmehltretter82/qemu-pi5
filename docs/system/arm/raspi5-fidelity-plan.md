# Pi 500+ QEMU fidelity plan: reproduce the RT test kernel hang

Written 2026-12-12. Status is tracked at the end of this file.

## Goal

On a Raspberry Pi 500+ (board revision 0x00e04190), a 7.4.0-rc3 PREEMPT_RT
kernel booted with the upstream `bcm2712-d-rpi-5-b.dtb` hangs silently: no
panic, no netconsole, no persistent journal. The same Image, DTB and command
line boot to userspace on `raspi500p`. The goal is a `raspi500p` that stops
where the board stops and names the device:

    bcm2712: CPU2 stalled reading 0x107d542000 (avs-monitor), power domain off

## Why the model boots today

Unmodelled BCM2712 and RP1 peripherals read as zero and accept every write at
once. Real silicon does not: a block whose power domain or clock is off can
stall the bus, a register can hold a value Linux waits on, a status bit can
never change. This plan replaces read-as-zero with hardware behaviour, taken
from measurements on the board rather than guessed.

Unmodelled peripherals the kernel touches before userspace (QEMU `-d unimp`,
boot order):

| Address | Device | Accesses |
|---|---|---|
| 0x107d517000, 0x107c502000, 0x107d510000 | L2 interrupt controllers | 155 |
| 0x107d508000, 0x107d504000 | GPIO, pinctrl (D0) | 163 |
| 0x107d208000 | RNG200 | 1322 |
| 0x107d542000 | AVS monitor, thermal (new in the 7.4 DTB) | 5 |
| 0x107d200000 | PM, watchdog | 6 |
| 0x1001504000 | brcmstb reset | 6 |
| 0x1000480000 | DWC2 USB (new in the 7.4 DTB) | 4 |
| RP1 +0xd0000..+0xf8000 | RP1 GPIO, pads, RIO (Ethernet PHY reset) | ~160 |
| RP1 +0x20c000, +0x30c000 | RP1 USB (DWC3/xHCI) | 2 |
| 0x1001100000 | SDIO2 (Wi-Fi) | 6 |
| 0x107c700000 | DVP (HDMI clocks) | 6 |

## Phase 0: facts from the board

Everything else is validated against these.

1. Software hang or bus stall: one tryboot with `softlockup_panic=1
   hung_task_panic=1 nmi_watchdog=1 hardlockup_panic=1
   sysctl.kernel.panic_on_rcu_stall=1` (with `panic=10` and a netconsole that
   has a local address). Back on the vendor kernel by itself means a
   software hang, and the trace comes over netconsole. Still dead means a
   bus stall, which phase 1 targets.
2. Register snapshots under the vendor kernel: read-only `/dev/mem` dumps of
   each suspect block whose power domain is on (as already done for the RP1
   clock manager). Never read a block whose domain is off: that read may
   itself stall the board.
3. Firmware state: every power domain (only 23 is on; USB, domain 6, is off)
   and clock state, and the DT fixups the firmware applies to an upstream DTB
   (memory, /chosen, MAC, serial, the failing bcm2712d0 overlay).
4. Vendor DTB (`bcm2712-rpi-500.dtb`) against the 7.4 DTB: which nodes 7.4
   enables that the vendor tree leaves off, with their power domains and
   clocks.
5. Optional, with the owner's consent: under the vendor kernel, read DWC2's
   GSNPSID while USB domain 6 is off. A stall proves "powered-off block =
   bus stall" on this SoC. Costs one power cycle.

## Phase 1: power and clock gating

* Build a gate map from the DT's `power-domains` and `clocks`, driven by the
  firmware model's domain and clock state and by the BCM2835 PM block.
* An access through a closed gate takes a configurable action,
  `-global bcm2712.gated-access=hang|serror|log`:
  * `hang`: stop the VM, as a stalled AXI transaction would stop the CPU;
    print address, device, domain, guest PC; leave the monitor usable.
  * `serror`: complete with a bus error (external abort).
  * `log`: continue and record.
* Tests: a qtest per action; a Linux boot with DWC2 enabled must stop in
  dwc2 when the USB domain is off.

### Phase 1 usage (implemented)

    -global bcm2712.gated-access=hang|serror|log      (default log)
    -global bcm2712.stall-ranges=0x107d542000+0xf00:avs-monitor,...

DWC2 (0x1000480000) stalls while the firmware model reports the USB power
domain off (legacy power id 3 / domain 6); it starts off, as on the board.
`serror` makes Linux print its own external abort with pc and call trace,
e.g. `pc : regmap_mmio_read32le` for a stall at 0x107d542200 (AVS
temperature, read by the thermal driver at 1.78 s). `hang` prints
`bcm2712: CPU3 stalled on read of 0x107d542200 (avs-monitor); pausing the
VM` and stops the guest.

## Phase 2: reset values and polled bits

In suspect order, seed each block with its phase 0 snapshot and model what
Linux polls:

1. AVS monitor and thermal: real temperature code, syscon.
2. RNG200: FIFO count and data.
3. RP1 USB: QEMU `usb-dwc3` / xHCI in BAR1 at +0x200000 and +0x300000.
4. DWC2: real ID registers when powered, the phase 1 gate when not.
5. L2 interrupt controllers: register file with interrupt routing.
6. GPIO, pinctrl, RP1 GPIO/pads/RIO: register files from the dumps.
7. PM/watchdog, reset controllers, DVP: reset values, self-clearing bits.
8. SDIO2: the CYW43455 SDIO model already in this tree (`sdio-wifi`).

## Phase 3: firmware fidelity

* Apply the firmware's DT fixups at load time, from the phase 0 capture.
* Follow `config.txt`/`tryboot.txt` where they change the DT.

## Phase 4: validation against the board

Three reference boots, each on QEMU and on hardware, compared at the first
divergence:

1. Vendor kernel with its own DTB: must boot.
2. P13 RT kernel with its DTB (sha256 `4ff6c1aa...`): must boot (it did on
   hardware).
3. RFC v4 stock RT kernel with the 7.4 DTB: must stop where hardware stops,
   with QEMU naming the device.

`scripts/pi500p-compare.sh` runs a kernel/DTB/cmdline, keeps the serial
log, gate and unimp traces and a "last device touched" report, and diffs
against a hardware log when one exists. A fix is tried in QEMU first, then
once on the board.

## Status

| Item | State |
|---|---|
| Read-as-zero fallback, firmware mailbox, PCIe1/2, rescal, RP1 + GEM + clocks, NVMe root | done (45954a0..3e7c792) |
| Phase 0.1 lockup-panic boot | pending |
| Phase 0.2 register snapshots | first attempt reset the board, see findings |
| Phase 0.3 firmware state | domains and clocks recorded; DT fixups pending |
| Phase 0.4 DTB comparison | done, evidence/pi500p-dt-diff-20261212.txt |
| Phase 0.5 deliberate stall | not authorised |
| Phase 1 gating | stall-ranges + DWC2/USB-domain gate with hang/serror/log done; DT-driven domain map pending |
| Phase 2 devices | pending |
| Phase 3 firmware DT fixups | memory hole, cmdline prefix, /chosen done |
| Phase 4 comparison script | pending |

## Findings

2026-12-12, 20:42 UTC. A read-only `/dev/mem` dump of the phase 0.2 blocks
under the vendor kernel (6.18.34+rpt-rpi-2712) froze the board; it reset
itself about a minute later, consistent with the 60 s hardware watchdog
(`/sys/class/watchdog/watchdog0/timeout`). The dump read, in order:
l2-intc 0x107d517000 (+0x10), 0x107c502000 (+0x30), 0x107d510600 (+0x30),
gpio 0x107d508500 (+0x40), 0x107d517c00 (+0x40), pinctrl 0x107d504100
(+0x20), rng 0x107d208000 (+0x20), avs-monitor 0x107d542000 (+0xf00),
pm 0x107d200000 (+0x604), reset 0x1001504318 (+0x30), dvp 0x107c700000
(+0x10), RP1 GPIO banks, RP1 USB 0 and 1 (+0x10000 each). Output was
buffered and lost, so the stalling address is not known yet. An earlier
run stopped with EINVAL on the first mmap (page 0x107d517000) before
reading anything.

So a plain CPU read of a BCM2712/RP1 register range can stall the bus on
this board, even with the vendor kernel and its drivers active. The next
dump writes and fsyncs each address to disk before reading it, so the
last line names the stalling register after the reset.

The board's journal is volatile (`no persistent journal was found`), so the
absence of earlier boots in `journalctl --list-boots` says nothing about how
far a test kernel got.

2026-12-12, phase 0.4. Against the live vendor device tree, the 7.4 DTB
enables two BCM2712 blocks the vendor tree explicitly disables: DWC2
(0x1000480000) and the bcm7271 L2 interrupt controller at 0x107d517000.
The vendor kernel never touches either. Both are prime suspects:

* 0x107d517000 was the first block of the phase 0.2 dump that froze the
  board (an earlier run had failed with EINVAL mapping that same page,
  before any read). It is also the first unmodelled block Linux touches in
  `raspi500p` (147 accesses, from early irqchip init).
* DWC2 sits in USB power domain 6, which the firmware leaves off.

Next board test, once approved: a single fsynced read of 0x107d517000
under the vendor kernel, then (if that is fine) DWC2's GSNPSID. In QEMU:
`stall-ranges=0x107d517000+0x10:l2-intc-7d517000` with `serror` shows
which driver and init call would hang there.

2026-12-12, QEMU with `gated-access=serror`:

* `stall-ranges=0x107d517000+0x10` aborts at 1.007 s in
  `brcmstb_l2_intc_probe` (platform_irqchip_probe). On the board, a stall
  there would come about 2.4 s before netconsole starts (3.38 s in QEMU)
  and before the console moves off the boot console. That matches the
  silent hang: no netconsole line, nothing persistent.
* A forced DWC2 stall aborts at 2.85 s in `dwc2_driver_probe` from deferred
  probe. Without forcing it, the gate never fires: Linux powers USB domain 6
  through the firmware before touching DWC2, as it should.

Hypothesis: the stock RT kernel hangs on the board when it probes the
bcm7271 L2 interrupt controller at 0x107d517000, which the vendor tree
leaves disabled. Board test that is cheaper than a register read: one
tryboot of the unchanged stock kernel with a DTB copy that only sets
`status = "disabled"` on that node (with `fdtput`). If it boots, the
hypothesis holds.

2026-12-12, 21:02 UTC, board test of that hypothesis: the stock RT kernel
with only the 0x107d517000 L2 interrupt controller disabled hung the same
way (no ping, no ssh, no netconsole line after 8 minutes; needs a power
cycle). The hypothesis is disproven as the sole cause. The L2 controller
may still stall a read (the frozen dump), but the boot hang needs another
block, or another reason. Since even built-in netconsole sends nothing,
the board stops before eth0 is up (3.4 s in QEMU) or never brings it up.

Next, in QEMU: put each remaining suspect touched before 3.4 s in
stall-ranges with `serror`, one at a time, and list the probe each would
stop; rank by whether the vendor kernel also touches it (a block the vendor
kernel uses is unlikely to stall).

2026-12-12, stall sweep (`scripts/pi500p-stall-sweep.sh`): one suspect at a
time in stall-ranges with `serror`. Time and the probe that would stop:

| Block | Stops at | In |
|---|---|---|
| l2-intc 0x107d510600 | 0.89 s | brcmstb_l2_edge_intc_probe |
| l2-intc 0x107d517000 | 1.01 s | brcmstb_l2_lvl_intc_probe |
| l2-intc 0x107c502000 | 1.09 s | brcmstb_l2_edge_intc_probe |
| gpio 0x107d508500 / 0x107d517c00 | 1.15 s | brcmstb_gpio_probe |
| pinctrl 0x107d504100 | 1.49 s | brcmstb_pmx_set |
| rng200 | 1.58 s | iproc_rng200_init |
| avs-monitor | 1.82 s | bcm2711_get_temp |
| sdio2 | 2.30 s | sdhci_reset |
| pm/watchdog | 2.55 s | bcm2835_wdt_probe |
| reset 0x1001504318 | 2.68 s | brcm_pcie_bridge_sw_init_set_generic |
| DWC2 (forced) | 2.85 s | dwc2_driver_probe |
| RP1 USB | 2.91 s | dwc3_core_probe |
| RP1 GPIO | 2.97 s | regmap read (rp1 pinctrl) |
| DVP | 3.20 s | clk_disable_unused |

Every one is before netconsole (3.38 s), so each would give the board's
silent hang. The vendor kernel uses all of them except DWC2 and the
0x107d517000 L2 controller (disabled in its tree), so a register stall of
those is unlikely. Each of the two has been ruled out alone on the board;
both together have not.

2026-12-12, phase 3 (firmware fixups, `-machine firmware-fixups=on`, the
default): raspi500p now applies what the Pi 5 firmware does to every DTB,
as recorded on the board: the VideoCore hole at 0x3fc00000-0x40000000,
the firmware's cmdline prefix (`numa=fake=8 pci=pcie_bus_safe
coherent_pool=1M ...`), and /chosen rpi-boardrev-ext and rpi-country-code.
With the board's live DT, the vendor kernel in QEMU now reproduces the
board's memory map line for line: eight fake NUMA nodes, the same ranges,
CMA at 0x3a000000. The stock RT kernel with the 7.4 DTB still boots to
userspace with the prefix and the hole, so neither causes the hang.

Vendor kernel in QEMU, differences from its real boot still to explain:
bcm2712-iommu probe warnings (IOMMU not modelled) and an "SP/PC alignment
exception" 1.1 s after /sbin/init (QEMU userspace). Note: `-d unimp` on a
long vendor-kernel run wrote 4.7 GB; use it only on short runs.

2026-12-12, phase 4.1 (vendor kernel, board dmesg against QEMU, timestamps
and numbers normalised): 268 common lines before, 276 after these fixes,
each checked against the board's dmesg:

* firmware variant start_cd and hash 086b83e3... (were "start", no hash);
* firmware RTC tags 0x30087/0x38087: rpi-rtc registers and counts from
  1970 at power-on, as on the board (the Pi 500+ has no RTC battery);
* RP1 SYSINFO chip id 0x20001927 (vendor rp1 driver said "wrong chip id");
* AVS RO_TEMP_STATUS with a valid 50 degC code (`-global
  bcm2712.avs-temp-mc=...`); the thermal zone no longer fails;
* /chosen kaslr-seed: "KASLR enabled", as on the board;
* tag replies no longer write past the tag's value buffer.

Still different: bcm2712-iommu (not modelled, WARNING in probe), RP1 USB
("not a DesignWare USB3 DRD Core"), SDIO2 caps (no base clock), GEM PTP,
the RP1 firmware mailbox, Bluetooth (UART to the CYW43455).
The stock RT kernel with the 7.4 DTB still boots to userspace with all of
this, KASLR included.

## Result (2026-12-13): the hang is reproduced

The bisect on the board (linux-locking-formal
`kernel/locking/rt-spin-trylock/rfc-v4/pi500/bisect/RESULTS.md`) found the
trigger: the 7.4 `bcm2712-d-rpi-5-b.dtb` root compatible is
`"raspberrypi,5-model-b-d0", "brcm,bcm2712-d0"`, without `"brcm,bcm2712"`.
With that, the Pi 5 firmware (2026-05-26) never enters the kernel: neither
Linux nor an 84-byte PSCI-reset image nor a 120-byte watchdog-reset image
runs, while the same DTB with `"brcm,bcm2712"` boots all three.

`raspi500p` now does the same when firmware-fixups is on (the default): it
reports `raspi5 firmware: root compatible lacks "brcm,bcm2712"` and keeps
every core powered off, so the guest is silent, as on the board.
`-machine firmware-fixups=off` boots such a DTB anyway.

None of the register-level models above was the cause. They stay, because
they make the model's boot match the board's dmesg.
