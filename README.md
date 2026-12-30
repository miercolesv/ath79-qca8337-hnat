# qca8337-hnat

Hardware NAT for OpenWrt routers with an AR8337/QCA8337 switch (ath79/generic). Made for the TP-Link Archer C7 v5.

The switch in these routers can do NAT by itself, but OpenWrt has no driver for that. This adds one as a kernel module.
It hooks into the normal "Hardware flow offloading" option of the firewall.

- LAN to WAN and back over cable is done by the switch, with hardly any CPU load
- Wi-Fi, IPv6 and PPPoE still go through the CPU

This is experimental. So far it has only been tested on a C7 v5 and not over long periods.

## Devices

Works: TP-Link Archer C7 v5

The Archer A7 v5 shares most of its device tree with the C7 v5 and might work, but is untested. The older AR8327 switch is not supported.

For other devices: the switch has to be connected to eth0 on port 0, with LAN and WAN as VLANs on it (eth0.1 and eth0.2).
The driver checks the chip and doesn't load on anything else.

## Install

Get the release for your exact OpenWrt version, e.g. v25.12.7-2 for 25.12.7. The package doesn't load on any other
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

It should say "state: routing".

To remove it:

```sh
apk del kmod-qca8337-hnat
cp /rom/usr/share/ucode/fw4.uc /usr/share/ucode/fw4.uc
reboot
```

## Good to know

- After a sysupgrade you have to install it again. Upgrading firewall4 overwrites fw4.uc.
- SQM and traffic statistics don't see offloaded traffic.
- New OpenWrt releases are built automatically, without testing them on a router first.

## Building

```sh
scripts/build_release.sh work 25.12.7
```

The patches directory has the same driver as a patch series for OpenWrt main (not tested on a router). How it
works is in docs/driver_design.md, the switch registers are in docs/hw_spec.md.

License: GPL-2.0-only
