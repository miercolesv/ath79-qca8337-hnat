# qca8337-hnat

Hardware NAT for OpenWrt routers with an AR8337/QCA8337 switch (ath79/generic). Made for the TP-Link Archer C7 v5.

The switch in these routers can do NAT by itself, but OpenWrt has no driver for that. This adds one as a kernel module.
It hooks into the normal "Hardware flow offloading" option of the firewall.

- LAN to WAN and back over cable is done by the switch, with hardly any CPU load
- Wi-Fi downloads are translated by the switch, the CPU only passes them on to the radio (about 20% less CPU time on
  the C7 v5)
- Wi-Fi uploads, IPv6 and PPPoE still go through the CPU

This is experimental. So far it has only been tested on a C7 v5 and not over long periods.

## Devices

Works: TP-Link Archer C7 v5

Same switch and port layout, should work but untested:

- TP-Link Archer A7 v5, A9 v6, C2 v3, C6 v2, C7 v4, TL-WR1043ND v4, TL-WR1043N v5
- D-Link DIR-842 C1, COVR-C1200 A1, COVR-P2500 A1
- EnGenius EPG5000, ESR1200, ESR1750
- ASUS RT-AC59U, COMFAST CF-E375AC, I-O DATA WN-AC1600DGR, Phicomm K2T, Sitecom WLR-8100, Xiaomi AIoT AC2350

Doesn't work: Archer C7 v1-v3, TL-WR1043ND v2/v3, TL-WDR3600 and TL-WDR4300 (older AR8327 switch), and everything outside
ath79/generic. IPQ806x routers often have the same switch, but OpenWrt uses a different driver there.

For other devices: the switch has to be connected to eth0 on port 0, with LAN and WAN as VLANs on it (eth0.1 and eth0.2).
The driver checks the chip and doesn't load on anything else.

## Install

Get the release for your exact OpenWrt version, e.g. v25.12.7-3 for 25.12.7. The package doesn't load on any other
version. Copy the files to the router:

```sh
scp -O kmod-qca8337-hnat-*.apk fw4.uc root@192.168.1.1:/tmp/
```

Then on the router:

```sh
apk add --allow-untrusted /tmp/kmod-qca8337-hnat-*.apk
cp /tmp/fw4.uc /usr/share/ucode/fw4.uc
reboot
```

fw4.uc is the stock file with a small fix, see firmware/fw4-offload-device.patch. If the release has no fw4.uc, your
OpenWrt version doesn't need it.

Now set Flow offloading type to "Hardware flow offloading" in LuCI under Network > Firewall, or:

```sh
uci set firewall.@defaults[0].flow_offloading=1
uci set firewall.@defaults[0].flow_offloading_hw=1
uci commit firewall
service firewall restart
```

To see if it works, start a download and run

```sh
cat /sys/kernel/debug/hnat-module/status
```

It should say "state: routing". There is also a file called wifi in the same place, with the packet counts for Wi-Fi.

To remove it:

```sh
apk del kmod-qca8337-hnat
cp /rom/usr/share/ucode/fw4.uc /usr/share/ucode/fw4.uc
reboot
```

## Good to know

- After a sysupgrade you have to install it again. Upgrading firewall4 overwrites fw4.uc.
- SQM and traffic statistics don't see offloaded traffic.
- If Wi-Fi starts after the firewall, run `service firewall reload` once.
- New OpenWrt releases are built automatically, without testing them on a router first.

## Building

```sh
scripts/build_release.sh work 25.12.7
```

The patches directory has the same driver as a patch series for OpenWrt main (wired only, not tested on a router). How it
works is in docs/driver_design.md, the switch registers are in docs/hw_spec.md.

License: GPL-2.0-only
