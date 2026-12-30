# How the driver works

All offload logic is in ar8327_hnat.c, which is part of patches/0001. The kernel module (module/hnat_loader.c) wraps that
file so it runs on an unmodified OpenWrt kernel, and adds the Wi-Fi part. The patch series builds it into the switch driver
of OpenWrt main (30e256f, kernel 6.18) instead.

The core only needs five callbacks: register read and write, members of a VLAN, port of a MAC address and the LAN netmask.

## Flows

The firewall's flowtable sends two rules per connection, one for each direction. The switch wants a single entry, so the
driver keeps the first rule and writes the entry when the second one arrives.

| Needed | Taken from |
|--------|-----------|
| private, remote and public address and port | either rule |
| gateway MAC, WAN MAC, WAN VLAN | LAN to WAN rule |
| client MAC, LAN MAC, LAN VLAN | WAN to LAN rule |
| switch ports | address table of the switch |
| LAN subnet | address of the interface on the LAN VLAN |

Port forwards end up as the same kind of entry with the two rules swapped.

There is one LAN subnet, one WAN VLAN and one gateway, set when the first flow arrives. Flows that need something else stay
in software until the table is empty.

The gateway's host entry uses 240.0.0.1 as its key. Only the ACL rule points to it, so nothing can reach it by address.

## Traffic that stays on the CPU

- packets without an entry
- TCP SYN, FIN and RST, TTL 0 and 1, fragments, IP options, UDP without checksum (ACL rules)
- everything addressed to the LAN subnet or to the router (ACL rules)
- anything other than TCP and UDP
- IPv6, multicast, PPPoE, plain routing, double NAT

The ACL rules also check for the router's MAC address, so bridged LAN traffic is never touched.

## Lifetime

- If the table is full the flow stays in software, and no new entries are tried for 250 ms.
- FIN and RST go to the CPU, the flowtable drops the flow and the entry is deleted.
- Every 10 s the driver removes entries the switch marks as expired.
- Before the switch is reset or reconfigured the driver stops and restores the registers.
- If a table command times out or a delete fails, routing in the switch is turned off right away. It only starts again
  after all tables could be flushed.

## Wi-Fi

The radios are attached to the CPU, so Wi-Fi packets always pass it. The switch can only take over the translation.

The module rewrites rules for a Wi-Fi interface or the bridge so that the client looks like a host behind switch port 0. A
hook on eth0 picks up the translated downloads and sends them directly to the right Wi-Fi interface, or through the bridge
if the flowtable only knows the bridge. It also sets a simple hash on each packet, since mac80211 would otherwise have to
dissect them all again.

Uploads can be offloaded too with wifi_upload=1 (up to 32 connections), but that saved less than one percentage point of
CPU load, so it's off by default. wifi=0 turns off everything for Wi-Fi.

## debugfs

In /sys/kernel/debug/hnat-module:

- status: state, number of entries, and why flows were left to software
- entries: all entries with their age
- counters: the eight packet and byte counters of the switch
- wifi: Wi-Fi interfaces, connections and packets

## Limits

- Offloaded packets bypass SQM, traffic counters and packet capture. The switch has only eight counters, so conntrack
  doesn't count them either.
- If the gateway changes its MAC address, existing connections keep the old one until they end.
