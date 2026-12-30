# QCA8337 L3 / NAPT register specification

Scope: what is needed to offload IPv4 NAPT between switch ports. Multi-byte values are 32-bit
switch registers reached over the usual paged MDIO access.

Source of each statement: **S** the published `qca-ssdk` source (ISC license), **I** inferred from how that code
behaves, **U** unknown. The driver works on an AR8337 rev. 2 with these settings, but not every detail was checked on
hardware.

Port numbering on the Archer C7 v5 (S): 0 = CPU, 1 = WAN, 2-5 = LAN.

## 1. Global registers

| Reg | Field | Meaning | Ev |
|-----|-------|---------|----|
| 0x0000 | 15:8, 7:0 | device ID (0x13), revision | S |
| 0x0030 | 2, 1, 0 | L3 enable, ACL enable, MIB enable | S |
| 0x0098 | 16, 15:0 | Atheros header length type, type value | S |
| 0x0210/0x0214 | 5, 6 per 8-bit port group | trap ARP reply / request to CPU | S |
| 0x0214 | 25 | PPPoE enable | S |
| 0x0418 | 0 | net isolation: block WAN frames addressed to private IPs | S |
| 0x0470, 0x0474 | 31:0 | private (LAN) base address, mask | S |
| 0x0620 | 27:26 | ARP command: 0 redirect to CPU, 1 copy, 2 forward | S |
| 0x0620 | 25:24 | IP source not found, used by the source guard: 0 forward, 1 drop, 2 redirect to CPU | S |
| 0x0620 | 23:22 | ARP source not found: 0 forward, 1 drop, 2 redirect to CPU | S |
| 0x0620 | 17 | NAT session not found: 0 redirect to CPU, 1 drop | S |
| 0x0620 | 10 | CPU port enable | S |
| 0x0c00 | 1, 0 | CPU VID enable; strip PPPoE on routed frames | S |
| 0x0c70 + 4*(port/2) | 11:0 even, 27:16 odd | default VID for routed frames, per port | S |
| 0x0c80 | 2 bits at 4*port | egress tagging of routed frames: 0 unmodified, 1 untag, 2 tag | S |
| 0x0e00 | 0 | router enable | S |
| 0x0e00 | 1; 15:8; 17:16 | ARP age mode; age time in 6 s units; lock time (1 = 100 us) | S |
| 0x0e04 | 3 bits at 3*port | ARP guard mode: 0 off, 1 MAC+IP, 2 MAC+IP+port | S |
| 0x0e0c | 14:8, 6:0 | hardware ARP learning from replies / requests, per port | S |
| 0x0e38 | 0, 1 | NAPT enable, NAT enable | S |
| 0x0e38 | 3:2 | NAPT mode: 0 full cone, 1 strict cone, 2 symmetric | S |
| 0x0e38 | 4 | allow overwriting entries on collision | S |
| 0x0e38 | 6:5 | NAT hash: 0 port, 1 address, 2 both | S |
| 0x0e44 | 10:0 | number of NAPT entries in use | S |

Vendor value for 0x0e38: `0x005F01CB` (S). The low bits decode as NAPT and NAT on, symmetric, no
overwrite, hash on both. The remaining bits (0x005F0180) set ageing: the vendor comment says 28 s
timer, step 4, and stop at age 1. Their field boundaries are **U**, so treat them as one constant.

## 2. Table command engine

NAPT, NAT and host tables share data registers and one command register.

Data words 0-6 are at 0x0e80 + 4*n. Word 7 is the command register, 0x0e58 (S):

| Bits | Field |
|------|-------|
| 31 | busy; write 1 to start |
| 20, 19, 18 | restrict flush/next to public IP index, source IP, age value |
| 17:8 | table index |
| 7 | result: 1 = success |
| 5:4 | table: 0 NAPT, 2 NAT, 3 host |
| 2:0 | operation: 1 flush, 2 add, 3 delete, 4 next, 5 search |

Sequence (S):
1. Wait for bit 31 = 0.
2. Write words 0-6, then word 7 with qualifiers and index but busy = 0.
3. Write word 7 again with table, operation and busy = 1.
4. Wait for bit 31 = 0. After a NAPT flush wait a further 10 ms.
5. **Read word 7 once more**, then test bit 7. The vendor code marks this second read as a hardware
   requirement.
6. Read words 0-6 and the index if the operation returns an entry.

Failure of `next` means no more entries; of `search`, not found; of `add`, no free slot.
All steps need one lock, because the registers are shared by all three tables.

Host-table commands while hardware ARP learning is on: learning must be off during the command and
the command may need up to 10 attempts (S). With learning always off this does not arise.

## 3. NAPT entry (1024 entries)

| Word | Bits | Field |
|------|------|-------|
| 0 | 31:0 | remote IPv4 address |
| 1 | 31:16, 15:0 | private port, remote port |
| 2 | 31:20 | private IPv4 bits 11:0 |
| 2 | 19:16, 15:0 | public IP index (section 6), public port |
| 3 | 27, 26:24 | counter enable, counter index |
| 3 | 23:22 | protocol: 0 TCP, 1 UDP, 3 GRE/PPTP |
| 3 | 21:20 | action: 0 mirror, 1 redirect to CPU, 2 copy to CPU, 3 forward |
| 3 | 19:0 | private IPv4 bits 31:12 |
| 4 | 3:0 | age |

- One entry covers both directions (I: the vendor adds one per connection).
- The switch picks the slot; the index comes back in word 7. Software computes no hash (S).
- Bucket layout is **U**. A full bucket shows up as a failed `add`.
- Delete is by key: the same words as for `add` (S). Delete by index is not supported.
- `next` starts after the given index; use 1023 to start. It returns the next match upwards (S).

Ageing: entries are added with age 0xE. Vendor code treats 0xE as "recently hit" and 1 as "expired"
(S). An expired entry stays until software deletes it. Traffic resetting the age to 0xE is **I**.

## 4. Host entry (128 entries): IP to next hop

| Word | Bits | Field |
|------|------|-------|
| 0 | 31:0 | IPv4 address |
| 4 | 31:0 | MAC bytes 2, 3, 4, 5 (byte 2 in 31:24) |
| 5 | 31 | address belongs to the CPU |
| 5 | 30:28 | port (7 = drop) |
| 5 | 27:16 | interface ID: ((VID - interface VID low) << 3) or interface index |
| 5 | 15:8, 7:0 | MAC bytes 0, 1 |
| 6 | 15 | IPv6 entry |
| 6 | 14:12 | age: 7 permanent, 6 fresh, 1 expired |
| 6 | 11, 10:7 | PPPoE enable, PPPoE session index |
| 6 | 6, 5:2 | counter enable, counter index |
| 6 | 1:0 | action, as for NAPT |

Host entries are searched and deleted by address. The index returned by `add` is what the
default-route rule refers to.

## 5. Router interface entry (8 entries)

Marks a destination MAC + VLAN as "ours", so the frame is routed instead of bridged.
Table at 0x5a900 + 16*i:

| Offset | Bits | Field |
|--------|------|-------|
| +0 | 31:0 | MAC bytes 2, 3, 4, 5 |
| +4 | 31:28, 27:16 | VID high bits 3:0, VID low |
| +4 | 15:8, 7:0 | MAC bytes 0, 1 |
| +8 | 9, 8, 7:0 | IPv6 route, IPv4 route, VID high bits 11:4 |

Words +0 and +4 must also be written to the edit copy at 0x2000 + 16*i, which supplies the source MAC
on egress (I). VID ranges must not overlap and may span at most 512 IDs. Clearing +8 disables the
entry.

## 6. Public address entry (16 entries)

To add address A at index i, write A to 0x2100 + 16*i and to 0x2f000 + 4*i, set bit i in 0x2f040,
then write A to 0x5aa00 + 16*i and 1 to 0x5aa04 + 16*i. To delete, clear the bit in 0x2f040 and the
valid word (S).

## 7. ACL rules used by HNAT (96 slots, lower slot wins (I))

Value words at 0x58000 + 32*n, mask words at 0x59000 + 32*n (5 each), action words at
0x5a000 + 16*n (3).

- Value word 4: bit 7 inverts the match, bits 6:0 are the source-port bitmap.
- Mask word 4: bits 7:6 = 3 for a single-slot rule, bits 2:0 rule type (2 = IPv4, 6 = byte window).
- IPv4 rule: word 0 destination, word 1 source, word 2 = dport 31:16, DSCP 15:8, protocol 7:0,
  word 3 = TCP flags 29:24, sport 15:0. In mask word 3, bits 17 and 16 select mask (1) rather than
  range (0) matching for the ports.
- Action word 1: bit 16 use next-hop pointer, bits 23:17 host-table index, bits 15:14 force L3 mode
  (1 = SNAT).
- Action word 2: bits 8:6 forward command: 0 normal, 1 copy to CPU, 3 redirect to CPU, 7 drop.

**Default route.** The switch has no route table for this. A rule on the LAN ports matches
"destination *not* in the LAN subnet" (inverted) and points to the gateway's host entry.

**TTL 0/1.** A byte-window rule matches our MAC and TTL & 0xFE = 0, and redirects to the CPU, since
the CPU has to send the ICMP error.

**Byte windows** are set up per port in 0x0218 + 4*port: L2 length 19:16 and offset 4:0, L3 length
23:20 and offset 9:5, L4 length 27:24 and offset 14:10. At most 16 bytes in total. The parts are
concatenated; byte 0 goes to bits 31:24 of word 3, continuing downwards through word 0.

**Rules over two slots.** A match on MAC fields plus IPv4 fields or a byte window takes two slots
(S). The first starts at an even slot and has mask word 4 bits 7:6 = 0, the last has 2. The action is
written to both.

Whether only the first matching rule applies or all of them are merged is **U**. Rules should give
the same result either way.

Bit order inside the TCP flags field is assumed to follow the TCP header (FIN = bit 0) (**I**).

## 8. Initialisation

1. CPU VID enable and routed-PPPoE strip (0x0c00 bits 1, 0).
2. ARP command = forward; ARP source not found = redirect to CPU; ARP guard mode 2 on the WAN port.
3. Net isolation on. CPU port enable. Router enable and L3 enable.
4. 0x0c80 = 0x2: tag towards the CPU, leave others unmodified (0x22 if WAN is tagged).
5. 0x0e38 = 0x005F01CB.
6. 0x0e00: lock time 1, ARP age mode 1. L3 enable. ACL enable.

Before this, flush the NAT, NAPT and host tables and clear all interface and public entries. Stock
also sets the header type 0xAAAA and header mode on port 0; OpenWrt must not.

A switch reset clears this state, so it must be replayed.

## 9. Counters

Eight shared counter sets at 0x2b000 + 16*i: ingress packets, ingress bytes, egress packets, egress
bytes (S). With 3-bit indexes there is no per-connection counter for 1024 entries. Idle detection must
use the age field.

Reading the counters appears to reset them (**I**).

## 10. Packets that must reach the CPU

| Case | Basis |
|------|-------|
| No NAPT session | 0x0620 bit 17 = 0 (S) |
| TTL 0/1 | explicit ACL (S) |
| TCP SYN/FIN/RST | the vendor removes an entry once conntrack leaves ESTABLISHED, which suggests the switch punts them (I). An explicit ACL removes the doubt. |
| Fragments | the vendor deletes the entry when the CPU sees a fragment of an offloaded flow, so at least some arrive there (I). Whether the switch mistranslates them is **U**. |
| IP options | **U** |
| ALG connections | never offloaded, a software decision (S) |
| UDP with checksum 0 | **U**. The vendor wrote a rule for this case but does not use it. |
| Destination without a host entry | **I**: the vendor relies on it for the router's own addresses |

## 11. PPPoE

Set 0x0214 bit 25; write the session ID to 0x2200 + 16*i and to 0x5f000 + 4*i; set the PPPoE bits in
the gateway host entry; use the default-route rule with force L3 mode = SNAT (S).

## 12. Open questions

1. Whether TCP control packets are punted without an ACL, and the TCP flag bit order.
2. Handling of fragments and IP options.
3. The ageing time that 0x005F01CB gives, and whether both directions refresh it.
4. NAPT bucket depth.
5. Whether several matching ACL rules are merged.
6. What happens to UDP without checksum, and to protocols without ports.

## 13. Wi-Fi clients at port 0

The stock firmware binds the gateway rule to port 0 as well as the LAN ports. The switch also translates uploads from
port 0 if a rule there matches the connection (addresses, protocol and ports) and selects the gateway's host entry,
with force mode 0. A single-slot IPv4 rule has mask word 4 = 0xc2.
