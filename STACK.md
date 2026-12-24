# What is in this branch

Work on `rtl_otto` and `rteth` for RTL838x on top of current OpenWrt main. The open pull requests come first, as they are online, the rest is
sorted by topic. It is rebased often, so take commits by their subject and not by their hash.

- **Needs** names the series that have to go in before. Without an entry a series applies to main and compiles there by itself. "The stack
  before it" means that it touches code that much of the stack touches as well: it has to be cut for main first.
- **Test** is from https://github.com/ehb/openwrt-realtek-agent, with the cases it passes on main and with the whole stack, both on a
  D-Link DGS-1210-10P (RTL8380M). What the driver refuses is skipped there, so there can be more cases with the stack than on main.
- RTL839x, RTL930x and RTL931x are compile tested unless a commit says something else.
- Commits marked "Work in progress" are not ready.

## Open pull requests

| Series | What you get | Commits | Needs | Test: main -> stack |
|---|---|---|---|---|
| [tx-ring](#tx-ring), openwrt#27061 | no flow hash per forwarded packet to pick a TX ring | 1 | - | `cpu-forward-rate` |
| [gateway-used](#gateway-used), openwrt#27753 | a gateway that only receives stays in hardware | 1 | - | `l3-gateway-idle` 4 of 6 -> 6 of 6 |
| [route-mtu](#route-mtu), openwrt#27773 | IPv4 routes with an MTU of their own | 2 | - | `l3-mtu` 14 of 23 -> 23 of 23 |
| [l3mdev-rule](#l3mdev-rule), openwrt#27774 | routes stay in hardware after a VRF is gone | 1 | - | `l3-vrf` 4 of 12 -> 12 of 12 |
| [gateway-wait](#gateway-wait), openwrt#27823 | a new route does not inherit the long wait of an old one | 1 | - | `l3-gateway-late` 5 of 7 -> 7 of 7 |
| [pause](#pause), openwrt#27800 | `ethtool -A` with autoneg off reaches the MAC | 2 | - | `port-pause` 3 of 6 -> 6 of 6 |
| [eth0-stats](#eth0-stats), openwrt#27809 | byte counters of eth0 in 64 bits | 1 | - | `conduit-stats` 2 of 2 -> 2 of 2 |
| [foreign-port](#foreign-port), openwrt#27818 | unknown unicast reaches bridge ports of other drivers | 1 | - | `bridge-foreign-port` 6 of 15 -> 15 of 15 |
| [flower-lag](#flower-lag), openwrt#27834 | flower rules on a member of a LAG | 1 | - | `tc-flower-lag` 3 of 7 -> 8 of 8 |
| [flower-order](#flower-order), openwrt#27761 | flower rules act by priority, not by age | 5 | flower-lag | `tc-flower-many` 9 of 11 -> 11 of 11<br>`nft-order` 6 of 7 -> 7 of 7<br>`tc-vs-l3` 10 of 12 -> 12 of 12 |
| [bad-source](#bad-source), openwrt#27860 | frames whose source is a group address, broadcast or all zeros are dropped, all families | 1 | - | `bridge-bad-source` 2 of 8 -> 8 of 8 |

## Not submitted yet

| Series | What you get | Commits | Needs | Test: main -> stack |
|---|---|---|---|---|
| [police](#police) | `matchall` police with the limiter of the port | 3 | - | `tc-rate` 4 of 4 -> 24 of 24 |
| [queues](#queues) | ETS and TBF qdiscs on RTL838x | 2 | police | `qos-ets-qtbf` skipped -> 12 of 12<br>`qos-prio` skipped -> 5 of 5 |
| [ipv4-via-ipv6](#ipv4-via-ipv6) | IPv4 routes with an IPv6 gateway are not refused, and no device is held for good | 2 | route-mtu | `l3-ipv4-via-ipv6` 2 of 5 -> 6 of 6 |
| [device-mtu](#device-mtu) | packets that may exceed the MTU of the way out go to the CPU | 1 | - | `l3-mtu` 14 of 23 -> 23 of 23 |
| [gateway-moved](#gateway-moved) | a route comes back once nobody else has the address of its gateway | 1 | the stack before it | `l3-standalone-vlan-routing` 2 of 3 -> 3 of 3 |
| [l3-lag](#l3-lag) | routes through a LAG | 4 | the stack before it | `l3-lag` 5 of 16 -> 16 of 16 |
| [upper-addresses](#upper-addresses) | macvlan and VRRP on a bridge | 4 | foreign-port, flower-order | `host-delivery` 24 of 40 -> 39 of 39<br>`bridge-vrrp` 4 of 10 -> 14 of 14 |
| [promiscuous](#promiscuous) | a promiscuous bridge sees unknown unicast | 2 | l3mdev-rule, upper-addresses | `host-delivery` 24 of 40 -> 39 of 39 |
| [port-vlan-upper](#port-vlan-upper) | frames of `lan1.10` stay with that device | 1 | the stack before it | `bridge-port-vlan-upper` 15 of 26 -> 26 of 26 |
| [bridges-apart](#bridges-apart) | two VLAN-aware bridges with the same VLAN | 3 | upper-addresses, static-fdb-lag, rtl93xx | `two-bridges` 4 of 11 -> 10 of 11 |
| [ageing](#ageing) | long ageing times, and 0 | 2 | - | `bridge-ageing-range` 2 of 4 -> 4 of 4 |
| [ageing-dsa](#ageing-dsa) | a longer ageing time after a short one (backports from 7.5) | 1 | - | `bridge-ageing` 1 of 3 -> 3 of 3 |
| [static-fdb-lag](#static-fdb-lag) | static entries on a bond | 2 | - | `lag-static-fdb` 4 of 14 -> 14 of 14 |
| [hairpin](#hairpin) | `hairpin on` per bridge port | 1 | the stack before it | `bridge-hairpin` skipped -> 39 of 40 |
| [flower-fields](#flower-fields) | more keys and actions in flower rules, and `protocol ip` leaves tagged frames alone | 8 | flower-order | `tc-flower` 65 of 71 -> 127 of 127 |
| [flower-police](#flower-police) | police in flower rules with the ACL meters of RTL838x | 1 | queues, flower-fields | `tc-rate` 4 of 4 -> 24 of 24 |
| [flower-indev](#flower-indev) | flower rules that name the ingress port | 1 | flower-police | `tc-flower` 65 of 71 -> 127 of 127 |
| [redirect](#redirect) | redirect and mirror to any port | 3 | the stack before it | `tc-redirect` 16 of 31 -> 30 of 31<br>`tc-mirror` 11 of 14 -> 14 of 14 |
| [flower-ports](#flower-ports) | TCP flags, port ranges and fragments in flower rules | 4 | the stack before it | `tc-flower` 65 of 71 -> 127 of 127 |
| [flower-refusals](#flower-refusals) | rules the switch does not take keep their place in the order, and tc says why | 3 | the stack before it | `tc-mirror` 11 of 14 -> 14 of 14<br>`tc-flower` 65 of 71 -> 127 of 127 |
| [actions](#actions) | more than one action per rule, `skbedit priority`, rewriting the DSCP | 3 | the stack before it | `tc-actions` 1 of 1 -> 21 of 21 |
| [shared-block](#shared-block) | one tc block or nft chain for several ports | 1 | the stack before it | `tc-shared-block` 3 of 6 -> 11 of 11 |
| [offload-off](#offload-off) | rules leave the switch after `hw-tc-offload off` | 1 | - | `tc-offload-off` 5 of 7 -> 7 of 7 |
| [sample](#sample) | `tc sample` | 3 | the stack before it | `tc-sample` skipped -> 15 of 15 |
| [red](#red) | RED qdiscs on RTL838x | 2 | the stack before it | `qos-red` skipped -> 10 of 10 |
| [dcbnl](#dcbnl) | priorities with `dcb` | 3 | police, rx-rings | - |
| [rx-rings](#rx-rings) | BPDUs survive a flood to the CPU, needs openwrt#27132 first | 4 | - | - |
| [tx-kick](#tx-kick) | one register read less per sent frame, 17 % more packets per second through the CPU; can stall the TX queue, see the commit | 1 | - | `cpu-forward-rate` |
| [tx-timestamps](#tx-timestamps) | software transmit timestamps | 1 | - | - |
| [l2-layout](#l2-layout) | one description of the L2 entries of RTL83xx | 2 | - | - |
| [buffer](#buffer) | use of the packet buffer with `devlink sb` | 1 | the stack before it | - |
| [eee](#eee) | EEE only on the port it is asked for | 1 | - | - |
| [counter-poll](#counter-poll) | no counter work before the switch is there | 1 | - | - |
| [pse-poll](#pse-poll) | the PSE notices when a device is plugged in | 1 | - | - |
| [tx-wake](#tx-wake) | a TX queue that a full ring has stopped starts again | 1 | - | - |
| [leds](#leds) | LEDs that software drives, on RTL930x (openwrt#25341 by MartB) and RTL838x, here for PoE | 4 | the stack before it | - |
| [rtl93xx](#rtl93xx) | RTL930x and RTL931x: LAG hashing and flushing, learning limit, mirrored frames. **Not tested, I have none**; covered by `lag-hw` and `tc-mirror` | 4 | - | - |
| [rtl839x](#rtl839x) | RTL839x: queues, WRED thresholds, EEE off. **Not tested, I have none** | 3 | - | - |

## Commits

### tx-ring

- eaba2579caac dsa: let the tagger choose the TX ring

### gateway-used

- c811731c4c4c l3: keep gateways in use by routed traffic probed

### route-mtu

- d7cb68691e13 dsa: l3: share the check for IPv4 routes left out
- d5ac6ba2442a dsa: l3: trap IPv4 routes with an MTU of their own

### l3mdev-rule

- 9e3ae6dd65ee dsa: l3: offload next to an unused l3mdev rule

### gateway-wait

- 51043557a798 dsa: l3: do not let a route wait for a minute by chance

### pause

- 7cb3bb0cec45 dsa: rtl83xx: apply the flow control that ethtool sets
- 5962d24a9dac dsa: rtl83xx: do not lose an EEE setting while a link comes up

### eth0-stats

- 61cc48ebca4d eth: count the bytes of eth0 in 64 bits

### foreign-port

- de310ae7061f dsa: send unknown unicast to bridge ports of other drivers

### flower-lag

- 2ad871fab98a dsa: match the ingress port of flower rules on LAG members

### flower-order

- 71f2a9263439 dsa: move the search for a free PIE entry out of the families
- 790dc06e9890 dsa: delete a flower rule by writing an empty entry
- cac96a1df733 dsa: keep the flower rules of a port in one logical PIE block
- 7104a2d222b4 dsa: note the order in which tc tries flower rules
- dbeae1883891 dsa: honour the precedence of tc flower rules in the PIE

### police

- 1f96ee0fb6fd dsa: rtl93xx: offload a matchall police to the limiter of a port
- 09d5f753299b dsa: rtl838x: offload a matchall police to the limiter of a port
- c204fc358074 kernel: dsa: offload matchall police only for all protocols

### queues

- 55e2c45e3701 dsa: rtl838x: offload a root ets qdisc
- f1aba87c4946 dsa: rtl838x: offload tbf qdiscs at the root and below ets

### ipv4-via-ipv6

- adcc8307a767 dsa: l3: accept IPv4 routes with an IPv6 gateway
- c381852b3901 dsa: l3: drop the old entry when 0.0.0.0/1 is replaced

### device-mtu

- 41e302e3d735 dsa: l3: leave packets to the CPU that may exceed the MTU

### gateway-moved

- dbd1860ffbb9 dsa: l3: place a route once the entry of its gateway is free

### l3-lag

- dd23d4c44199 dsa: l3: note the device of a gateway in one place
- f72a051a1267 dsa: rtl93xx: name a port in a next hop behind a LAG
- af6bcba80c09 dsa: rtl83xx: let the members of a LAG route to each other
- 452b438768b6 dsa: l3: offload routes through a LAG

### upper-addresses

- ebbe73436981 dsa: scan the VLAN uppers of a bridge in a function of its own
- 587a82f128dc dsa: enter the addresses of all uppers of a bridge
- c74cc82fa816 dsa: leave an address to the port that uses it
- e954d35304f5 dsa: rtl838x: copy frames for a shared address to the CPU

### promiscuous

- 979f89487525 dsa: l3: move the netlink listener to a file of its own
- 173fc0f48137 dsa: send unknown unicast to the CPU for a promiscuous bridge

### port-vlan-upper

- 30551e0001b3 dsa: rtl83xx: keep the frames of VLAN devices on bridge ports

### bridges-apart

- 39597bc751a1 dsa: remember where each bridge has a static address
- 2faaa20b25c4 dsa: map the VLANs of a bridge to VIDs in one place
- 086090694365 dsa: keep the addresses of bridges in the same VLAN apart

### ageing

- 91a37a6825a7 dsa: rtl83xx: take a long ageing time as it is
- d692b5839b72 dsa: do not keep addresses forever with an ageing time of 0

### ageing-dsa

- ec1c3a843de3 kernel: backport fixes for the DSA ageing time

### static-fdb-lag

- 38bffff3c3ae dsa: offload static FDB entries on a LAG
- 3652103034d0 kernel: bridge: notify switchdev when the user moves an fdb entry

### hairpin

- 81189351b207 dsa: offload hairpin mode

### flower-fields

- 03c462f418b5 dsa: accept vlan_ethtype in tc flower rules
- 69fd1c13ab02 dsa: do not match tagged frames by the protocol behind the tag
- c70a52aa1c0e dsa: check IP TOS/proto in PIE template verification
- 271fb29bd01c dsa: check ethertype in PIE template verification
- 3ce25658868b dsa: offload the tc flower pass action
- 38843592ad20 dsa: clear the counter of a flower rule before it goes live
- 8da681b1b653 dsa: match IP TOS/traffic class in tc flower
- 58f29dbf30a4 dsa: match VLAN priority and DEI in tc flower

### flower-police

- ab496c75e6d6 dsa: offload tc police to the ACL meters of RTL838x

### flower-indev

- b3be8597d05b dsa: match ingress device in tc flower

### redirect

- e41d299e46d8 dsa: rtl838x: copy through a mirror group in tc flower rules
- 6f8b89b4d8ee dsa: rtl83xx: redirect to any port in tc flower rules
- d3ba4990c984 dsa: rtl838x: give mirror targets a higher queue threshold

### flower-ports

- 44d7fb57f5a9 dsa: match no ports in later IP fragments
- 8a0e2d107b02 dsa: offload tcp_flags in tc flower rules
- 6dc400bb027c dsa: offload port ranges in tc flower rules
- 133a95e65c26 dsa: offload ip_flags frag/nofirstfrag in tc flower rules

### flower-refusals

- 69ea2354e903 dsa: do not mix port mirrors and tc flower rules
- fac3a71b486f dsa: keep the order of flower rules the switch does not take
- ca3e4522471d dsa: say why a tc rule is not offloaded

### actions

- ebc62ef61e31 dsa: take more than one action in a tc flower rule
- 275a6f58c5a2 dsa: rtl838x: offload skbedit priority in tc flower rules
- 292832fbb363 dsa: rtl838x: offload rewriting the DSCP in tc flower rules

### shared-block

- 08a54c97622f dsa: keep the flower rules of ports that share a tc block apart

### offload-off

- 29dc60a2b650 kernel: dsa: take tc rules out of the hardware with hw-tc-offload off

### sample

- c9e37d8f4feb rtl839x: offload packet sampling
- 4441ecb05965 dsa: set the sample rate of a port in a callback
- 16ce211ae8c2 rtl838x: offload packet sampling

### red

- 4acee167d3d4 dsa: rtl93xx: check the parameters of RED in a function
- 993d25d1d76e dsa: rtl838x: offload RED qdiscs

### dcbnl

- 581b4de733c4 dsa: let all families use the priority groups of dcbnl
- f5c3fbe74e57 dsa: rtl838x: add the priority operations of dcbnl
- f236e3eeb3c0 dsa: rtl839x: add the priority operations of dcbnl

### rx-rings

- 4d2b0f387201 eth: make the number of used RX rings a per SoC setting
- 8a8d9e85a9f6 eth: allow RX rings of different length
- e46b1437a5e2 dsa: set the CPU priority of all trap reasons on RTL838x
- 4140186c0e91 eth: set up all eight RX rings on RTL838x

### tx-kick

- 4f27d204ebba eth: keep DMA_IF_CTRL for the TX kick on RTL83xx

### tx-timestamps

- 6a170a6b5c50 eth: take software transmit timestamps

### l2-layout

- 2a4b1dfa9c3c dsa: rtl83xx: read the VID of IP multicast entries
- a7cd827e20de dsa: rtl83xx: decode L2 entries from a layout table

### buffer

- 265b37fa9f02 rtl838x: show the use of the packet buffer

### eee

- 5a8127a8e0f1 dsa: enable EEE only on the port it is asked for

### counter-poll

- 1f39152bcca4 dsa: start to poll the counters once the switch is registered

### pse-poll

- 2d546dfb2301 pse-pd: realtek-pse-mcu: poll for power delivery changes

### bad-source

- 5fa6c8c3c5b6 dsa: drop frames from an address no station can have

### tx-wake

- c467259eabaa eth: wake a TX queue that a full ring has stopped

### leds

- 8bdeb7f93639 dsa: rtl930x: add software-controlled LEDs
- e3c1047fd80b WIP realtek: dsa: rtl838x: add software-controlled LEDs
- 7eaea8d0a1ac add CLOUD and PoE LEDs for Zyxel XMG1915
- 0cf1571c0d8f WIP realtek: dgs-1210-10p: show PoE on the port LEDs

### rtl93xx

- f18e5c6b524b dsa: rtl93xx: spread IP frames over a LAG with layer2 hashing
- 44c94b952154 dsa: rtl93xx: forget the addresses behind a LAG
- e159ae133d55 dsa: rtl930x: do not trap frames once 16383 addresses are learnt
- 6b33ce811af6 dsa: rtl93xx: mirror frames as they are

### rtl839x

- f59fedc3fc37 dsa: rtl839x: use all queues of a port
- 597e32be3682 dsa: rtl839x: set the WRED thresholds of all drop precedences
- f481e109adcb dsa: rtl839x: let EEE be turned off
