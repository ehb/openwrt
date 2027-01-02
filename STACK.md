# What is in this branch

Work on `rtl_otto` and `rteth` for RTL838x on top of current OpenWrt main. Small clean-ups come first, then the open pull
requests as they are online, and the rest is sorted by topic. It is rebased often, so take commits by their subject and not by their hash.

- **Needs** names the series that have to go in before. Without an entry a series applies to main and compiles there by itself. "The stack
  before it" means that it touches code that much of the stack touches as well: it has to be cut for main first.
- The first table has every test of https://github.com/ehb/openwrt-realtek-agent that is red on main or does not run there, on a D-Link
  DGS-1210-10P (RTL8380M). "green (23)" means that all 23 cases pass. What the driver refuses is skipped, so the branch can have more cases
  than main. Several series for one test: each of them turns some of its cases green.
- RTL839x, RTL930x and RTL931x are compile tested unless a commit says something else.
- Commits marked "Work in progress" are not ready.

## A test is red. What fixes it?

| Test | main | with this branch | Series |
|---|---|---|---|
| `bridge-ageing-range` | **1 of 5 red** | green (5) | [ageing](#ageing) |
| `bridge-fdb-flush` | **2 of 3 red** | green (3) | [fdb-flush](#fdb-flush) |
| `bridge-hairpin` | skipped | green (40) | [hairpin](#hairpin), [lag-left](#lag-left) |
| `bridge-mst` | **10 of 13 red** | green (13) | [mst](#mst) |
| `bridge-multicast` | **1 of 11 red** | green (11) | [mdb-shared](#mdb-shared) |
| `bridge-port-vlan-upper` | **11 of 26 red** | green (26) | [port-vlan-upper](#port-vlan-upper) |
| `bridge-vrrp` | **6 of 11 red** | green (15) | [upper-addresses](#upper-addresses) |
| `host-delivery` | **16 of 40 red** | green (38) | [upper-addresses](#upper-addresses), [promiscuous](#promiscuous) |
| `l3-flowtable` | skipped | **2 of 29 red** | [flowtable](#flowtable) |
| `l3-hw-contract` | **1 of 15 red** | green (15) | [rp-filter](#rp-filter) |
| `l3-lag` | **11 of 16 red** | green (16) | [l3-lag](#l3-lag) |
| `l3-mtu` | **7 of 23 red** | green (23) | [device-mtu](#device-mtu) |
| `lag-static-fdb` | **14 of 19 red** | green (19) | [static-fdb-lag](#static-fdb-lag) |
| `port-vlan-bridge` | **23 of 45 red** | green (50) | [port-vlan-upper](#port-vlan-upper) |
| `port-vlan-same-vid` | **34 of 44 red** | green (43) | [port-vlan-upper](#port-vlan-upper) |
| `ptp-hwtstamp` | skipped | green (13) | [ptp](#ptp) |
| `qos-ets-qtbf` | skipped | green (13) | [queues](#queues) |
| `qos-prio` | skipped | green (17) | [queues](#queues), [dcbnl](#dcbnl) |
| `qos-red` | skipped | green (10) | [red](#red) |
| `rx-checksum` | **5 of 5 red** | green (5) | [rx-checksum](#rx-checksum) |
| `tc-flower` | **8 of 89 red** | green (142) | [pie-tables](#pie-tables), [flower-fields](#flower-fields), [flower-indev](#flower-indev), [flower-ports](#flower-ports), [flower-refusals](#flower-refusals) |
| `tc-mirror` | **2 of 14 red** | green (21) | [redirect](#redirect), [flower-refusals](#flower-refusals), [mirror-tag](#mirror-tag) |
| `tc-offload-off` | **1 of 5 red** | green (6) | [offload-off](#offload-off) |
| `tc-redirect` | **15 of 41 red** | green (41) | [redirect](#redirect) |
| `tc-sample` | skipped | green (15) | [sample](#sample) |
| `tc-shared-block` | **3 of 6 red** | green (11) | [shared-block](#shared-block) |
| `tc-vlan-modify` | skipped | green (27) | [vlan-modify](#vlan-modify) |
| `two-bridges` | **9 of 16 red** | green (16) | [bridges-apart](#bridges-apart), [bridges-apart-tagged](#bridges-apart-tagged) |

## Open pull requests

| Series | What you get | Commits | Needs |
|---|---|---|---|
| [iso-tidy](#iso-tidy), openwrt#28244 | the masks of port isolation are written by one function for registers and one for tables | 4 | - |
| [flower-fragments](#flower-fragments), openwrt#28245 | flower rules for a protocol match the later fragments of a packet as well, on RTL930x. **Not tested, I have none** | 1 | - |
| [route-order](#route-order), openwrt#28180 | a new or deleted prefix moves one route per prefix length and no longer all behind it | 2 | - |
| [fdb-flush](#fdb-flush), openwrt#27759 | `brport/flush` and `fdb_flush` of a port reach the switch, RSTP needs that (by Yamar50) | 1 | - |
| [ipv4-via-ipv6](#ipv4-via-ipv6), openwrt#28157 | the switch routes IPv4 prefixes with an IPv6 gateway | 1 | route-order |
| [ageing](#ageing), openwrt#28178 | an ageing time of 0 | 1 | - |
| [tx-kick](#tx-kick), openwrt#28187 | no register read per sent frame, 15 % more packets per second through the CPU | 2 | - |
| [rx-checksum](#rx-checksum), openwrt#27999 | the driver no longer claims to have checked TCP and UDP checksums (openwrt#26031); costs TCP throughput, `ethtool -K eth0 rx on` brings the old default back | 1 | - |
| [mem-prefetch](#mem-prefetch), openwrt#28186 | the memory controller reads ahead: 12 % more packets per second through the CPU, 16 % more TCP from the switch | 1 | - |
| [init-scripts](#init-scripts), openwrt#28037 | init scripts start fewer processes, and `enabled` does not wait for a lock | 3 | - |
| [hotplug-scripts](#hotplug-scripts), openwrt#28043 | hotplug events and boolean options start fewer processes | 2 | - |
| [host-routes](#host-routes), openwrt#27724 | host routes for the neighbours of a connected network, on RTL930x (by vankxr), off until `l3_host_synthesis` is set. **Not tested with this stack** | 2 | the stack before it |
| [flowtable](#flowtable), openwrt#26013 | nft flowtables with `flags offload`: the switch routes connections that the firewall has let through. For RTL930x by vankxr, the last commits add RTL83xx. Off until `l3_flow_offload` is set. Two cases of the test stay red until the netfilter patch of openwrt#27039 is in, with it all pass | 19 | the stack before it |

## Not submitted yet

| Series | What you get | Commits | Needs |
|---|---|---|---|
| [l2-access](#l2-access) | two functions read and write the L2 table, where there were 16 | 3 | - |
| [vlan-profile](#vlan-profile) | no dump of the VLAN profile | 1 | - |
| [pie-tables](#pie-tables) | the rows of the packet inspection engine come from tables with the bit numbers of the SDK, not from shifts | 5 | - |
| [mst](#mst) | two bridges with MST do not share their states, and a new member of a LAG gets those of the LAG | 3 | - |
| [rp-filter](#rp-filter) | packets with a wrong source are dropped while rp_filter is on | 1 | - |
| [police](#police) | `matchall` police with the limiter of the port | 3 | - |
| [broadcast](#broadcast) | broadcast storm control as a tc rule, also on RTL838x and RTL839x (RTL93xx is on main). On RTL8380M, on main with this series alone: with a limit of 100, 100 of 1229 broadcasts per second pass. RTL839x is not tested. | 2 | - |
| [queues](#queues) | ETS and TBF qdiscs on RTL838x | 2 | police |
| [device-mtu](#device-mtu) | packets that may exceed the MTU of the way out go to the CPU | 1 | - |
| [l3-lag](#l3-lag) | routes through a LAG | 4 | the stack before it |
| [upper-addresses](#upper-addresses) | macvlan and VRRP on a bridge | 3 | - |
| [promiscuous](#promiscuous) | a promiscuous bridge sees unknown unicast | 2 | upper-addresses |
| [port-vlan-upper](#port-vlan-upper) | frames of `lan1.10` stay with that device, whether the bridge below filters VLANs or not (RTL83xx). If it does not, and `lan1.10` and `lan2.10` are in a bridge of their own, RTL838x and RTL839x (not tested) forward between the two in the switch, and keep them apart if they are isolated | 10 | the stack before it |
| [bridges-apart](#bridges-apart) | two VLAN-aware bridges with the same VLAN | 4 | the stack before it |
| [bridges-apart-tagged](#bridges-apart-tagged) | two VLAN-aware bridges with the same VLAN, also with tagged ports in it. RTL838x only so far | 9 | the stack before it |
| [ageing-l2](#ageing-l2) | one function sets the ageing time on all families | 2 | ageing, l2-access |
| [static-fdb-lag](#static-fdb-lag) | static entries on a bond | 2 | - |
| [hairpin](#hairpin) | `hairpin on` per bridge port | 1 | the stack before it |
| [lag-left](#lag-left) | broadcasts reach a LAG that stays in the bridge after its last switch port left (kernel patches from netdev, in review) | 1 | the stack before it |
| [mdb-shared](#mdb-shared) | multicast groups that share a MAC address (kernel patches of glavvra4 from netdev, in review) | 1 | - |
| [flower-fields](#flower-fields) | more keys and actions in flower rules, and `protocol ip` leaves tagged frames alone | 5 | - |
| [flower-police](#flower-police) | police in flower rules with the ACL meters of RTL838x | 1 | queues, flower-fields |
| [flower-indev](#flower-indev) | flower rules that name the ingress port | 1 | flower-police, pie-tables |
| [redirect](#redirect) | redirect and mirror to any port | 3 | the stack before it |
| [flower-ports](#flower-ports) | TCP flags, port ranges and fragments in flower rules | 4 | the stack before it |
| [flower-refusals](#flower-refusals) | rules the switch does not take keep their place in the order, and tc says why | 4 | the stack before it |
| [actions](#actions) | more than one action per rule, `skbedit priority`, rewriting the DSCP | 3 | the stack before it |
| [shared-block](#shared-block) | one tc block or nft chain for several ports | 1 | the stack before it |
| [offload-off](#offload-off) | `hw-tc-offload off` is refused while a port has rules in the switch, so that none stays there unseen | 2 | - |
| [mirror-tag](#mirror-tag) | mirror and redirect rules that put a VLAN tag in front, so that an analyser behind another switch gets the frames | 2 | the stack before it |
| [vlan-modify](#vlan-modify) | `tc` rules that change the VLAN of what comes in, for bridges that filter VLANs; else the CPU does it | 1 | the stack before it |
| [sample](#sample) | `tc sample` | 3 | the stack before it |
| [red](#red) | RED qdiscs on RTL838x | 2 | the stack before it |
| [dcbnl](#dcbnl) | priorities with `dcb` | 3 | police, rx-rings |
| [rx-rings](#rx-rings) | BPDUs survive a flood to the CPU, needs openwrt#27132 first | 4 | rtl839x, tx-kick |
| [sram](#sram) | the code of the packet path runs from the on-chip SRAM: 50 % more packets per second through the CPU, 26 % more TCP from the switch | 2 | mem-prefetch |
| [tx-timestamps](#tx-timestamps) | software transmit timestamps | 1 | - |
| [ptp](#ptp) | hardware timestamps for PTP over Ethernet on RTL838x, and the clock of the switch | 7 | the stack before it |
| [l2-layout](#l2-layout) | one description of the L2 entries of RTL83xx | 2 | l2-access |
| [buffer](#buffer) | use of the packet buffer with `devlink sb` | 1 | the stack before it |
| [eee](#eee) | EEE is set for each port on its own (openwrt#28141 by glavvra4). Found by reading, on RTL8380M main behaves the same | 1 | - |
| [pse-poll](#pse-poll) | the PSE notices when a device is plugged in | 1 | - |
| [hotplug-sysctl](#hotplug-sysctl) | each new network device starts 7 processes instead of 15 or more (openwrt#27541 by sch-m) | 1 | - |
| [functions-split](#functions-split) | scripts read the helpers for packages only when they use them | 1 | - |
| [running-hook](#running-hook) | procd runs `running` only for the few scripts that wait for it (openwrt/procd#91, the patch here is that one) | 2 | init-scripts |
| [fw4-empty-zone](#fw4-empty-zone) | an interface without a firewall zone does not start fw4 a second time (openwrt/firewall4#140, the patch here is that one) | 1 | - |
| [leds](#leds) | LEDs that software drives, on RTL930x (openwrt#25341 by MartB) and RTL838x, here for PoE | 4 | the stack before it |
| [rtl93xx](#rtl93xx) | RTL930x and RTL931x: flushing of a LAG, learning limit. **Not tested, I have none**; covered by `lag-hw` | 2 | - |
| [rtl931x-cam](#rtl931x-cam) | a static address no longer ends up in the CAM, where RTL931x does not look (branch `realtek-931x-wip-l2-cam`). **Not tested, I have none** | 1 | l2-access |
| [rtl839x](#rtl839x) | RTL839x: queues. **Not tested, I have none** | 2 | - |

## Commits

### iso-tidy

- [3c851e31205d](https://github.com/ehb/openwrt/commit/3c851e31205d7609deded480586e6b3268a7e62a) dsa: remove unused rtl9300_dump_debug()
- [10963ecd91ba](https://github.com/ehb/openwrt/commit/10963ecd91ba6cf47f1a726ab30a0a6c6843c86e) dsa: iso: remove the dump of the port masks
- [0db88cc40011](https://github.com/ehb/openwrt/commit/0db88cc400112d439d51b1192b63029b131e5b3f) dsa: iso: write the port mask of the CPU port as a whole
- [e4de39b2f6a6](https://github.com/ehb/openwrt/commit/e4de39b2f6a6b6c60d26958aebd7d0e894f60b7f) dsa: iso: set port masks with one function for each layout

### l2-access

- [2a03d87a8a35](https://github.com/ehb/openwrt/commit/2a03d87a8a355be388a173b7a564056626c09b6e) dsa: l2: look entries up by their L2 index
- [cc614255d3c0](https://github.com/ehb/openwrt/commit/cc614255d3c0c3cee37b00459919144cd697f68d) dsa: l2: read entries with one function for all families
- [6229ce546379](https://github.com/ehb/openwrt/commit/6229ce5463790361441056ab471e3e164d51751f) dsa: l2: write entries with one function for all families

### vlan-profile

- [57054f2ccda4](https://github.com/ehb/openwrt/commit/57054f2ccda49127bbe53e34620745980045cb8c) dsa: vlan: remove the dump of the VLAN profile

### flower-fragments

- [635fbf7cad6e](https://github.com/ehb/openwrt/commit/635fbf7cad6e66ae632e891c7a3e59cef1e7ad3c) dsa: rtl930x: fix matching the protocol of later IP fragments

### route-order

- [f8821519a36a](https://github.com/ehb/openwrt/commit/f8821519a36a9cb646738983a536cfa1d8f2ad5a) dsa: l3: move one route per prefix length
- [60f8af84be70](https://github.com/ehb/openwrt/commit/60f8af84be709a400c939921f6d06b69ab80d913) dsa: l3: copy rows only on RTL930x

### pie-tables

- [c6f2359841fd](https://github.com/ehb/openwrt/commit/c6f2359841fd9e76bfd470b2734e692f340d78b8) dsa: pie: take the masks of port and template from the family
- [3ee351ff1fee](https://github.com/ehb/openwrt/commit/3ee351ff1fee479f45b18e90e67de4e8f98c02d6) dsa: pie: keep the values and masks of a match in one struct
- [8a0a43546256](https://github.com/ehb/openwrt/commit/8a0a4354625615d35cc2ced6e4b8fe92aefcdd13) dsa: pie: fill the rows of RTL838x from tables
- [da645ef0242b](https://github.com/ehb/openwrt/commit/da645ef0242bbdf57dd08ad39fe97eca5c10507f) dsa: pie: fill the rows of RTL839x from tables
- [1f63963a18f9](https://github.com/ehb/openwrt/commit/1f63963a18f9d238281bcc4817fbd0fe9a561eb4) dsa: pie: fill the rows of RTL93xx from tables

### mst

- [bef2518fe0e4](https://github.com/ehb/openwrt/commit/bef2518fe0e481adf883f6ced686f1b0a907b3f9) dsa: fix MSTIs with a second bridge
- [a45add75bfa3](https://github.com/ehb/openwrt/commit/a45add75bfa348869a2f511716382ab106e106c5) dsa: fix the MSTI of a VLAN that a bridge adds again
- [4d9f9e33b27e](https://github.com/ehb/openwrt/commit/4d9f9e33b27ed1348c070aa6592317173f669d5d) dsa: fix the MST states of a new LAG member

### rp-filter

- [438d882bf2ce](https://github.com/ehb/openwrt/commit/438d882bf2ce7c12e99489939d4b8c83d9b3c2e3) dsa: l3: leave IPv4 routes to the CPU while rp_filter is on

### fdb-flush

- [613499f8228a](https://github.com/ehb/openwrt/commit/613499f8228af8de6ff8076bd07bdf0d8f107f99) dsa: honor explicit bridge port FDB flushes

### police

- [8945bffb4c08](https://github.com/ehb/openwrt/commit/8945bffb4c08080b638e752aecebf50a2710b7b8) dsa: rtl93xx: offload a matchall police to the limiter of a port
- [e676b567c5cf](https://github.com/ehb/openwrt/commit/e676b567c5cfe77bf55e49ecb1190434fbdfe9b3) dsa: rtl838x: offload a matchall police to the limiter of a port
- [3069d0b686ac](https://github.com/ehb/openwrt/commit/3069d0b686ac7f6a188bab7b2707f171e64eefcf) kernel: dsa: offload matchall police only for all protocols

### broadcast

- [ca7eaa677db6](https://github.com/ehb/openwrt/commit/ca7eaa677db63b9cef018d6bd556d0857ccd5b43) dsa: rtl838x: offload broadcast storm control
- [1e3e90a56d52](https://github.com/ehb/openwrt/commit/1e3e90a56d52e9efd7e53d4daac97e48ba79139d) dsa: rtl839x: offload broadcast storm control

### queues

- [2cb4143edcb0](https://github.com/ehb/openwrt/commit/2cb4143edcb04c79e21375f64b169e1ef4bbf942) dsa: rtl838x: offload a root ets qdisc
- [f06d81439d9b](https://github.com/ehb/openwrt/commit/f06d81439d9bbf255d320dfdc35fb407aad86c97) dsa: rtl838x: offload tbf qdiscs at the root and below ets

### ipv4-via-ipv6

- [f7b2e4a3ca94](https://github.com/ehb/openwrt/commit/f7b2e4a3ca9474852c32b5b285eb66c1d6da1227) dsa: l3: offload IPv4 routes with an IPv6 gateway

### device-mtu

- [44be8809bb48](https://github.com/ehb/openwrt/commit/44be8809bb48fda124b2bce6198a38b1c50badd5) dsa: l3: leave packets to the CPU that may exceed the MTU

### l3-lag

- [804eb4c90efc](https://github.com/ehb/openwrt/commit/804eb4c90efc2125fb1c4430f610f680c6ad8019) dsa: l3: note the device of a gateway in one place
- [e730f17dda2c](https://github.com/ehb/openwrt/commit/e730f17dda2c77ef561cdc301f5f1ee851107ba3) dsa: rtl93xx: name a port in a next hop behind a LAG
- [835e23b6d3c1](https://github.com/ehb/openwrt/commit/835e23b6d3c1c3e433cbb49f7972c88b1dd18733) dsa: rtl83xx: let the members of a LAG route to each other
- [248384fd99f4](https://github.com/ehb/openwrt/commit/248384fd99f46716257589cfa2043128dd6e4b32) dsa: l3: offload routes through a LAG

### upper-addresses

- [b2554bfe2548](https://github.com/ehb/openwrt/commit/b2554bfe2548c2f041dda7ba092c46b02bdb1eea) dsa: enter the addresses of all uppers of a bridge
- [727ef5dfb7da](https://github.com/ehb/openwrt/commit/727ef5dfb7dabb0a64d326436dde777b678c13e9) dsa: leave an address to the port that uses it
- [0027b183286b](https://github.com/ehb/openwrt/commit/0027b183286bf0257790a9b461b662c8abb87140) dsa: rtl838x: copy frames for a shared address to the CPU

### promiscuous

- [8b220dfeeafa](https://github.com/ehb/openwrt/commit/8b220dfeeafa59a7ff10aab0503a995f8e630cff) dsa: l3: move the netlink listener to a file of its own
- [a24a3fe23731](https://github.com/ehb/openwrt/commit/a24a3fe2373151f19655c07344a21dcd871111eb) dsa: send unknown unicast to the CPU for a promiscuous bridge

### port-vlan-upper

- [478a2417cdd9](https://github.com/ehb/openwrt/commit/478a2417cdd9e647c4ba907b6f05096d2ca32713) dsa: rtl838x: learn nothing in VLAN 0
- [02f2108ff44f](https://github.com/ehb/openwrt/commit/02f2108ff44f3c16d980335bd3eed1a9b5654039) dsa: pie: share the helpers for traps and tagged frames
- [4943ebbaef8f](https://github.com/ehb/openwrt/commit/4943ebbaef8fc0ae99ce64263975e0a0e9ff9d65) dsa: rtl83xx: keep the frames of VLAN devices on bridge ports
- [7611abed78e8](https://github.com/ehb/openwrt/commit/7611abed78e8b0c918fe1a3147012594625a7f10) eth: rtl838x: tell a trap for an unknown address from a copy
- [07ec48a87ff0](https://github.com/ehb/openwrt/commit/07ec48a87ff05f6cdcbba3ea5497058a676635e3) dsa: let a port of a bridge trap all that is new to the switch
- [42cd911f18a7](https://github.com/ehb/openwrt/commit/42cd911f18a7cbf8b9a1e865b4169f1e21976372) dsa: rtl838x: forward between VLAN devices in a bridge
- [5a613f48c2a7](https://github.com/ehb/openwrt/commit/5a613f48c2a784fd359848eb369250a92cfc265f) dsa: rtl838x: keep isolated VLAN devices apart in the switch
- [c58975ab0d3c](https://github.com/ehb/openwrt/commit/c58975ab0d3c045ac4354d9c473d6d031168c750) dsa: rtl839x: forward between VLAN devices in a bridge
- [1f4b1b745e4d](https://github.com/ehb/openwrt/commit/1f4b1b745e4defff6c9adf009ec83bc1255b520d) dsa: rtl83xx: trap the frames of VLAN devices on VLAN-aware bridges, too
- [6af1b8817a35](https://github.com/ehb/openwrt/commit/6af1b8817a355b24fab7d683f0587f5ec1398e65) dsa: refuse a bridge VLAN that another port has as a VLAN device

### bridges-apart

- [b3efae992f61](https://github.com/ehb/openwrt/commit/b3efae992f613f401c43936fe351b1851fcb687d) dsa: remember where each bridge has a static address
- [40fc51413704](https://github.com/ehb/openwrt/commit/40fc5141370465e0e821885f5e2ed6fac1facf3f) dsa: remember which bridges have a group on the CPU port
- [1b543c8b7a4a](https://github.com/ehb/openwrt/commit/1b543c8b7a4a46914ad9d421475ae01df3b6d5d5) dsa: map the VLANs of a bridge to VIDs in one place
- [e9c6780a7b95](https://github.com/ehb/openwrt/commit/e9c6780a7b958518a4cee9d4aaa506e7a290aaba) dsa: keep the addresses of bridges in the same VLAN apart

### bridges-apart-tagged

- [245542caa8b6](https://github.com/ehb/openwrt/commit/245542caa8b66af48665877ced9da6307282c681) dsa: rtl838x: put CPU copies before the tag gate
- [0a3b44dc1fcb](https://github.com/ehb/openwrt/commit/0a3b44dc1fcbdaedbf6d75c18a1ab04f4dd09bd9) dsa: tell the inner PVID from the outer one
- [3a1a413c4240](https://github.com/ehb/openwrt/commit/3a1a413c42400253e42552fa3268bc95c3e5a901) dsa: count the VLANs a port sends with a tag
- [e330990a4f10](https://github.com/ehb/openwrt/commit/e330990a4f10c3dfa3b35de448be7b9e60a0401d) dsa: rtl838x: look up addresses in the outer VID
- [53ff5407d1d8](https://github.com/ehb/openwrt/commit/53ff5407d1d85defa4f6f1db9dcecff26cbeb721) dsa: rtl838x: use reserved VIDs for tagged VLANs
- [85094329c3bf](https://github.com/ehb/openwrt/commit/85094329c3bf5f2fea76e7bcf6a0633648e7056a) dsa: rtl838x: allow an outer VID on mixed ports
- [6ae593b8bd88](https://github.com/ehb/openwrt/commit/6ae593b8bd886b1ddef3b7f5bed95c1bdf7b166a) dsa: rtl838x: retry the rules for the outer VID
- [6ce2faae714a](https://github.com/ehb/openwrt/commit/6ce2faae714ae4ec56816e7c925b15c2d2bb2943) dsa: rtl838x: route VLANs with an outer VID
- [ae1bb9ac91a9](https://github.com/ehb/openwrt/commit/ae1bb9ac91a9261ed21eb87deabd428e030b2edc) dsa: rtl838x: keep bridges apart in tagged VLANs

### ageing

- [1769853179a0](https://github.com/ehb/openwrt/commit/1769853179a0dda4ade14c6d4e03eae77f9f43f5) dsa: fix an ageing time of 0

### ageing-l2

- [c395a848e90a](https://github.com/ehb/openwrt/commit/c395a848e90a0ee6ada4060694231ca2dc65b7af) dsa: l2: do not read back the ageing time
- [2f41894af7e8](https://github.com/ehb/openwrt/commit/2f41894af7e8d8ad535f20d32a9d7054e069da21) dsa: l2: set the ageing time in one function for all families

### static-fdb-lag

- [16624f657836](https://github.com/ehb/openwrt/commit/16624f657836ddec00022e6a0e1e789fa2f13555) dsa: offload static FDB entries on a LAG
- [bd587c8a7c61](https://github.com/ehb/openwrt/commit/bd587c8a7c61f4a3a8d5ddaa60fed3c4ae780302) kernel: bridge: notify switchdev when the user moves an fdb entry

### hairpin

- [0403402f2875](https://github.com/ehb/openwrt/commit/0403402f2875d6cd82c76a19e051bc12d30bcc96) dsa: offload hairpin mode

### lag-left

- [2d141deb7da6](https://github.com/ehb/openwrt/commit/2d141deb7da6abe76a1c3f666bdd737ae0185d80) bridge: forget the hwdom of a port that stops the offload

### mdb-shared

- [f8495bf0eb2f](https://github.com/ehb/openwrt/commit/f8495bf0eb2fa8791bfd0780ed0fe3065fef0ed1) dsa: count the multicast groups that share an entry

### flower-fields

- [26737ec3e851](https://github.com/ehb/openwrt/commit/26737ec3e851f402924f761c03cb628930eb083f) dsa: accept vlan_ethtype in tc flower rules
- [7d611649412e](https://github.com/ehb/openwrt/commit/7d611649412ebd5cf225ae324d13ac6a322cb553) dsa: do not match tagged frames by the protocol behind the tag
- [ac30cb2bde13](https://github.com/ehb/openwrt/commit/ac30cb2bde138f2c991b36f7b2cc5c3fe777f391) dsa: offload the tc flower pass action
- [9129e92470e6](https://github.com/ehb/openwrt/commit/9129e92470e6926993142d92c6056aab76184089) dsa: match IP TOS/traffic class in tc flower
- [dd599c4d74e6](https://github.com/ehb/openwrt/commit/dd599c4d74e6bd84ef628600f5102dc5baba041c) dsa: match VLAN priority and DEI in tc flower

### flower-police

- [f0f5778dea1c](https://github.com/ehb/openwrt/commit/f0f5778dea1c3387ae0cb60c787f883f5880ce1e) dsa: offload tc police to the ACL meters of RTL838x

### flower-indev

- [3fb9b98cdb75](https://github.com/ehb/openwrt/commit/3fb9b98cdb7521e786b45f771c75226436ef692e) dsa: match ingress device in tc flower

### redirect

- [79e44102170d](https://github.com/ehb/openwrt/commit/79e44102170d6233876a962b73d7c235af92d309) dsa: rtl838x: copy through a mirror group in tc flower rules
- [d80ec81df618](https://github.com/ehb/openwrt/commit/d80ec81df618ab2898faf86c73935bf959842b23) dsa: rtl83xx: redirect to any port in tc flower rules
- [c3d81120f7f5](https://github.com/ehb/openwrt/commit/c3d81120f7f5bb7c7e33c3edcde4ae60efdf02b2) dsa: rtl838x: give mirror targets a higher queue threshold

### flower-ports

- [764c79f80636](https://github.com/ehb/openwrt/commit/764c79f806362550941583820fc084a1c53907c9) dsa: match no ports in later IP fragments
- [99e146e7440a](https://github.com/ehb/openwrt/commit/99e146e7440a6d2d08caf05abcaae3ba16e8c0ea) dsa: offload tcp_flags in tc flower rules
- [90fe734c714d](https://github.com/ehb/openwrt/commit/90fe734c714d2686e58c2055662659cf9590f174) dsa: offload port ranges in tc flower rules
- [178b730cb1f2](https://github.com/ehb/openwrt/commit/178b730cb1f279ab14cfbe78e75608e9a6bc4aae) dsa: offload ip_flags frag/nofirstfrag in tc flower rules

### flower-refusals

- [7497993197f7](https://github.com/ehb/openwrt/commit/7497993197f757f6f17f269ad2c7a4a91fdda95c) dsa: do not mix port mirrors and tc flower rules
- [0fbbb0239600](https://github.com/ehb/openwrt/commit/0fbbb02396002b7b1555e1aa4cb6d9766524563a) flower: tell drivers the order of the masks
- [39d46f944527](https://github.com/ehb/openwrt/commit/39d46f944527da4b0d3efd498a15d7b5ca96c504) dsa: keep the order of flower rules the switch does not take
- [82ea793f18e5](https://github.com/ehb/openwrt/commit/82ea793f18e58e3c03124838feb32604b284849e) dsa: say why a tc rule is not offloaded

### actions

- [b750ce0a9249](https://github.com/ehb/openwrt/commit/b750ce0a9249e0d1232d72e1fa47c4ccdb7de21b) dsa: take more than one action in a tc flower rule
- [cd014a2367fe](https://github.com/ehb/openwrt/commit/cd014a2367fe77e73ea26127280961fe2559a3db) dsa: rtl838x: offload skbedit priority in tc flower rules
- [7080cb22befc](https://github.com/ehb/openwrt/commit/7080cb22befc5b2cfcceb4e5c73b6b2850ef323d) dsa: rtl838x: offload rewriting the DSCP in tc flower rules

### shared-block

- [698990c9ad6e](https://github.com/ehb/openwrt/commit/698990c9ad6e12f0326c7f2d7cf27bfd4ecb8916) dsa: keep the flower rules of ports that share a tc block apart

### offload-off

- [dd0c5e4873c4](https://github.com/ehb/openwrt/commit/dd0c5e4873c41c6ff681281dd034cb17cf65856d) kernel: dsa: keep hw-tc-offload on while a port has rules in hardware
- [7479aae17bf4](https://github.com/ehb/openwrt/commit/7479aae17bf4763eb88ffc351a7a9340a5c6518e) kernel: dsa: return an error for a matchall rule the port does not hold

### mirror-tag

- [01ef93fe2329](https://github.com/ehb/openwrt/commit/01ef93fe23294057a0dc8dfc5db6d14f9f7c5aac) dsa: remove the VLAN actions no flower rule reaches
- [109633db814d](https://github.com/ehb/openwrt/commit/109633db814defd2c5b6157fc741d3f39a8fa21e) dsa: rtl838x: put a VLAN tag on what flower rules mirror and redirect

### vlan-modify

- [6ba1943cd214](https://github.com/ehb/openwrt/commit/6ba1943cd21403bd36d92caf7ca7d2119963028b) dsa: rtl838x: offload changing the VLAN in tc flower rules

### sample

- [d387ed8a2911](https://github.com/ehb/openwrt/commit/d387ed8a2911fe0c3c17bcb3232e51004cc90d88) rtl839x: offload packet sampling
- [0de93dcbfb82](https://github.com/ehb/openwrt/commit/0de93dcbfb82c47e88dcd0ea59c97f4860a31f6b) dsa: set the sample rate of a port in a callback
- [ebb40e767a87](https://github.com/ehb/openwrt/commit/ebb40e767a87476ab474ef5f1a4804e3d6ca9c0b) rtl838x: offload packet sampling

### red

- [c28961c21718](https://github.com/ehb/openwrt/commit/c28961c2171897c78b6a51fcd9c10d6f0afbc31f) dsa: rtl93xx: check the parameters of RED in a function
- [2ebe31a6f9a3](https://github.com/ehb/openwrt/commit/2ebe31a6f9a3e0eb099589b37f2d34797ff07ce1) dsa: rtl838x: offload RED qdiscs

### dcbnl

- [ceea7b695ef1](https://github.com/ehb/openwrt/commit/ceea7b695ef16f8709cba22543fae2e36c944800) dsa: let all families use the priority groups of dcbnl
- [ba9f012307cc](https://github.com/ehb/openwrt/commit/ba9f012307cc10caeaeff0bdb4fc434643ea2fcb) dsa: rtl838x: add the priority operations of dcbnl
- [8a057aae0a04](https://github.com/ehb/openwrt/commit/8a057aae0a04beb80a8363785a21e968b77bb4fc) dsa: rtl839x: add the priority operations of dcbnl

### rx-rings

- [b5eebf5b5422](https://github.com/ehb/openwrt/commit/b5eebf5b54227fa0859077dfe21737ae49cb5d9c) eth: make the number of used RX rings a per SoC setting
- [409010be5ee9](https://github.com/ehb/openwrt/commit/409010be5ee9ca143211c1c69512728d6b262689) eth: allow RX rings of different length
- [ba659d66ba12](https://github.com/ehb/openwrt/commit/ba659d66ba1267cf401b87a932828aa2d54432f0) dsa: set the CPU priority of all trap reasons on RTL838x
- [2a3fe437f4e0](https://github.com/ehb/openwrt/commit/2a3fe437f4e0ca517ea8d4eed38605f9775df958) eth: set up all eight RX rings on RTL838x

### tx-kick

- [2fc9e654bbc1](https://github.com/ehb/openwrt/commit/2fc9e654bbc1dc03f4c0afc361c9aaa605c6abcf) eth: write DMA_IF_CTRL as a whole when the DMA starts
- [7b137c26b638](https://github.com/ehb/openwrt/commit/7b137c26b6385dc8c31e694e7f077efcfb52391e) eth: do not read DMA_IF_CTRL for each sent frame

### rx-checksum

- [e12439f72351](https://github.com/ehb/openwrt/commit/e12439f723511ca94c8c006c7a85adaf31bf4275) eth: do not claim to have checked TCP and UDP checksums

### mem-prefetch

- [babc3de112cc](https://github.com/ehb/openwrt/commit/babc3de112cc2815be42f6e6eb448d7a47cd9213) rtl838x: let the memory controller read ahead

### sram

- [aafd3c5100b5](https://github.com/ehb/openwrt/commit/aafd3c5100b5c3ca10367494f0acec3a7e585923) rtl838x: link the code of the packet path together
- [c005c80b5e87](https://github.com/ehb/openwrt/commit/c005c80b5e876ad828306206120166e42328a1c9) rtl838x: run the packet path from the on-chip SRAM

### tx-timestamps

- [2df0b86ee0a6](https://github.com/ehb/openwrt/commit/2df0b86ee0a6826c2fc3201a909572dd168d7a67) eth: take software transmit timestamps

### ptp

- [aec80a5dc2e8](https://github.com/ehb/openwrt/commit/aec80a5dc2e8da1a2a2be41639c19d360b55f66b) dsa: rtl838x: add the PTP clock
- [6e5cdcd3fdae](https://github.com/ehb/openwrt/commit/6e5cdcd3fdae12718f6e8413ba8cc99cbcedb3ea) eth: rtl838x: keep trapped PTP frames out of the bridge
- [6e27b371b369](https://github.com/ehb/openwrt/commit/6e27b371b36965a430507a6feddf1585ceee36c8) dsa: rtl838x: timestamp received PTP frames
- [cf37c3ceaf75](https://github.com/ehb/openwrt/commit/cf37c3ceaf75995d0fd8082b445c69fea9ec4310) dsa: rtl838x: timestamp transmitted PTP frames
- [bbd26462463f](https://github.com/ehb/openwrt/commit/bbd26462463fac22258b0009d90e9158490a2612) dsa: look for PTP frames only with receive timestamps on
- [f5b8143c1b10](https://github.com/ehb/openwrt/commit/f5b8143c1b10c2eb66d48780db2dffad1e2b0bad) dsa: rtl838x: keep PTP working next to a port without a link
- [a7560540a98b](https://github.com/ehb/openwrt/commit/a7560540a98baac74d0431afb494973cc4058811) rtl838x: enable PTP support

### l2-layout

- [20e5ed2c497a](https://github.com/ehb/openwrt/commit/20e5ed2c497ab4699e757344552ab192fcd0fd53) dsa: rtl838x: read the VID of IP multicast entries
- [2c49cea6f2e8](https://github.com/ehb/openwrt/commit/2c49cea6f2e82df5b498384412ab50f5e7ea3763) dsa: rtl83xx: decode L2 entries from a layout table

### buffer

- [9de875d72f53](https://github.com/ehb/openwrt/commit/9de875d72f5355fa42651545972c65eb96897099) rtl838x: show the use of the packet buffer

### eee

- [2ced0f2f8b81](https://github.com/ehb/openwrt/commit/2ced0f2f8b81acc33032e7d18999012ed5f2f8e2) dsa: enable EEE only on the port it is asked for

### pse-poll

- [8901ab31f98f](https://github.com/ehb/openwrt/commit/8901ab31f98fc72733b3e85b4f1e5b0d6791dc89) pse-pd: realtek-pse-mcu: poll for power delivery changes

### hotplug-sysctl

- [874154c66c51](https://github.com/ehb/openwrt/commit/874154c66c5166da4e8165179be4c52ab299426e) base-files: 00-sysctl: check for device entries first

### init-scripts

- [83b3c50ad0cf](https://github.com/ehb/openwrt/commit/83b3c50ad0cf63c39ca5294a94e6e7105173ec27) procd: procd.sh: start fewer processes to take the lock
- [7b7d879fa33d](https://github.com/ehb/openwrt/commit/7b7d879fa33d7d43d79ee7b329e5823efe0369ee) base-files: rc.common: start fewer processes
- [a8ced23be07a](https://github.com/ehb/openwrt/commit/a8ced23be07a4b178fc1aba988d4d09947f02d88) base-files: rc.common: do not wait for a lock to answer "enabled"

### hotplug-scripts

- [f2814586dee5](https://github.com/ehb/openwrt/commit/f2814586dee594986a29361f3e202ba5273f73e3) base-files: hotplug-call: list the scripts without ls
- [e42d0fdb9d38](https://github.com/ehb/openwrt/commit/e42d0fdb9d382e0ad4a2558485f9f9ad6d0a89c2) base-files: functions.sh: no subshell for each boolean option

### functions-split

- [09eae1d6b9d7](https://github.com/ehb/openwrt/commit/09eae1d6b9d7e6850ebff79b03d86cb291b049c3) base-files: functions.sh: read the package helpers on first use

### running-hook

- [d9248837ee5f](https://github.com/ehb/openwrt/commit/d9248837ee5fb7864a96a93c78c08cbb0166694f) base-files: rc.common: tell procd which scripts wait for their service
- [c15ff2ccd012](https://github.com/ehb/openwrt/commit/c15ff2ccd01294e268df5b2ee2c2145f4d917fb2) WIP procd: run "running" only for scripts that wait for their service

### fw4-empty-zone

- [3a92fb0edf4f](https://github.com/ehb/openwrt/commit/3a92fb0edf4fc50f854a50f545fea6c763600514) WIP firewall4: do not ask for a zone without a name

### leds

- [0f8269ca8f02](https://github.com/ehb/openwrt/commit/0f8269ca8f02e9bd0b2f1ff1a9fa91de5a2983b9) dsa: rtl930x: add software-controlled LEDs
- [87bb0ed7d712](https://github.com/ehb/openwrt/commit/87bb0ed7d7127c6e5fcad441c5117641f7fe219f) WIP realtek: dsa: rtl838x: add software-controlled LEDs
- [d12041a2ad99](https://github.com/ehb/openwrt/commit/d12041a2ad99e2406e8a338b6a9ebc70f69cb004) add CLOUD and PoE LEDs for Zyxel XMG1915
- [99c6d5671771](https://github.com/ehb/openwrt/commit/99c6d5671771322244e827f0fca3d2f088ae5499) WIP realtek: dgs-1210-10p: show PoE on the port LEDs

### host-routes

- [4d2953d2a666](https://github.com/ehb/openwrt/commit/4d2953d2a666b8242d365bf9015c5fce38aa1ab1) dsa: l3: synthesize host routes for resolved neighbours
- [9d2837812fef](https://github.com/ehb/openwrt/commit/9d2837812fef83cbfd211aebae1310be80b3ef0a) dsa: l3: list synthesized hosts under their prefix

### flowtable

- [7ac996f263bb](https://github.com/ehb/openwrt/commit/7ac996f263bba7bccc4ffa16c79adfbfb289018f) dsa: pie: prepare the reserved blocks for flow offload
- [67264344aa25](https://github.com/ehb/openwrt/commit/67264344aa25527951d3f0478c96418df92a3f86) dsa: pie: add flow rule programming
- [d45ec5a3a4d2](https://github.com/ehb/openwrt/commit/d45ec5a3a4d2814617ba1a61d9bfcc4e4afad094) dsa: let switch drivers offload flow tables
- [82f1f8acc648](https://github.com/ehb/openwrt/commit/82f1f8acc648c73d91f2073747a60f45a89da22a) dsa: flow: add neighbour tracking for offloaded flows
- [ced9f89dbe34](https://github.com/ehb/openwrt/commit/ced9f89dbe34ea55e9481ebca2e2dfc31c68dffb) dsa: flow: bind nftables flowtables to the switch
- [d67b5ffbdc53](https://github.com/ehb/openwrt/commit/d67b5ffbdc5359ab5b52d9d62a90d06ba4355dfa) dsa: flow: offload conntrack flows through the PIE
- [4335ef374a6d](https://github.com/ehb/openwrt/commit/4335ef374a6d1000a8a5a4cf86075ea9d405ea33) dsa: flow: withdraw flows when forwarding state changes
- [e8445218b51d](https://github.com/ehb/openwrt/commit/e8445218b51d998921da7d46163a6546a6060d1f) dsa: l3: add a parameter to enable flow offload
- [82b274f48ba6](https://github.com/ehb/openwrt/commit/82b274f48ba613b0b56ae6891d98ca21ff8fd021) dsa: flow: add debugfs diagnostics
- [41da2f71828d](https://github.com/ehb/openwrt/commit/41da2f71828daa41dd33f04cea6883f31bb5a11f) dsa: flow: call what only RTL930x has through a struct
- [a2f071bcf6bc](https://github.com/ehb/openwrt/commit/a2f071bcf6bcdf7dd3f5d372218e120e039a676b) dsa: pie: ask for reserved rows where tc looks for one
- [3eb7c6ad7789](https://github.com/ehb/openwrt/commit/3eb7c6ad7789a8c65a7abea7c00b07779040f6f6) dsa: stats: hand out packet counters that start from zero
- [f6182a682833](https://github.com/ehb/openwrt/commit/f6182a68283300427b2b6f758ef91102b37bd3f8) dsa: l3: let the CPU route everything on RTL83xx
- [50fd62ed6d4a](https://github.com/ehb/openwrt/commit/50fd62ed6d4a1a12c5f43abc1e39737187e542bb) dsa: l3: split off what a flow needs on every family
- [bdbab1721777](https://github.com/ehb/openwrt/commit/bdbab1721777a55531a7bcbe9e0336bfb58a204d) dsa: fdb: compare what the L2 entry of a next hop names
- [2977cdee35a9](https://github.com/ehb/openwrt/commit/2977cdee35a99a88467f50cc9252d82e3a6895c1) dsa: flow: do not set up a flow while there is no room
- [1a068ca6711f](https://github.com/ehb/openwrt/commit/1a068ca6711fd1fa07deb92e13e3671c9bf8add8) dsa: pie: let flow offload reserve two blocks on RTL83xx
- [028b6e52f4dd](https://github.com/ehb/openwrt/commit/028b6e52f4dde09bbc4dab3c5d804853d554464f) dsa: flow: offload flows on RTL83xx
- [59482467702c](https://github.com/ehb/openwrt/commit/59482467702c0fd9c83919bece7985825c6b919a) dsa: flow: follow the VIDs a bridge has in the switch

### rtl93xx

- [a3771d78174c](https://github.com/ehb/openwrt/commit/a3771d78174ca8c5b3464c1ef8b0df476a6c65bf) dsa: rtl93xx: forget the addresses behind a LAG
- [dfa308a07776](https://github.com/ehb/openwrt/commit/dfa308a0777665b7632bcfeaf078617f3f07923e) dsa: rtl930x: do not trap frames once 16383 addresses are learnt

### rtl931x-cam

- [a6ddc61fded3](https://github.com/ehb/openwrt/commit/a6ddc61fded326242e08f0ea88ebe97e39e00af7) dsa: rtl931x: keep L2 entries out of the CAM

### rtl839x

- [f3ec267a1836](https://github.com/ehb/openwrt/commit/f3ec267a183658a694a3b4f81d387e9b0ba8151b) dsa: set the queue of each priority in one function
- [23bcdc10761e](https://github.com/ehb/openwrt/commit/23bcdc10761e1523542967f3b95089eb28a11ed3) dsa: rtl839x: use all queues of a port
