#!/bin/bash
# Freeze one suspect block at a time (gated-access=serror) and report which
# probe would stop on it, and when.
# Run from a directory holding Image, dt74.dtb (7.4 bcm2712-d-rpi-5-b.dtb) and
# nvme-root.img; QEMU defaults to this tree's build.
Q=${QEMU:-$(cd "$(dirname "$0")"/.. && pwd)/build/qemu-system-aarch64}
CMD="console=tty1 root=PARTUUID=3959e5e0-02 rootfstype=ext4 fsck.repair=yes rootwait=60 oops=panic panic=10 loglevel=7 ignore_loglevel log_buf_len=8M sysrq_always_enabled=1 cfg80211.ieee80211_regdom=DE cgroup_enable=memory netconsole=6666@192.168.1.201/eth0,6666@192.168.1.128/ earlycon=pl011,mmio32,0x107d001000 keep_bootcon"
while read -r range name; do
    [ -z "$range" ] && continue
    timeout 90 "$Q" -M raspi500p -m 16G -accel tcg -display none \
        -serial file:sweep.serial -monitor none -no-reboot \
        -kernel Image -dtb dt74.dtb \
        -drive if=none,id=nv,file=nvme-root.img,format=raw,snapshot=on \
        -device nvme,drive=nv,serial=pi500p,bus=pcie1 \
        -global bcm2712.gated-access=serror \
        -global "bcm2712.stall-ranges=$range:$name" \
        -append "$CMD" >/dev/null 2>&1
    t=$(grep -m1 'Internal error' sweep.serial | awk '{gsub(/[][]/,""); print $1}')
    f=$(sed -n '/Call trace/,$p' sweep.serial | sed -n '2,4p' | sed 's/^\[[^]]*\] *//' | tr -s ' ' | paste -sd'<' - | cut -c1-110)
    printf '%-18s %9s %s\n' "$name" "${t:-none}" "${f:-boots, init runs: $(grep -c 'Run /sbin/init' sweep.serial)}"
done <<'EOF'
0x107c502000+0x30 l2-intc-7c502000
0x107d510600+0x30 l2-intc-7d510600
0x107d508500+0x40 gpio-7d508500
0x107d517c00+0x40 gpio-7d517c00
0x107d504100+0x20 pinctrl-7d504100
0x107d208000+0x28 rng200
0x107d542000+0xf00 avs-monitor
0x107d200000+0x604 pm-watchdog
0x1001504318+0x30 reset-1504318
0x107c700000+0x10 dvp
0x1001100000+0x100 sdio2
0x1f000d0000+0x30000 rp1-gpio
0x1f00200000+0x200000 rp1-usb
EOF
