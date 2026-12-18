# Scenario files

A scenario file describes a whole P4sim experiment: the P4 switches with their programs and flow tables, or a topology whose routes the runner fills; the hosts and the links between them; the traffic of the hosts: ns-3 applications, streams of frames with headers of your choice, and workloads of TCP flows; telemetry; the results to write; and checks of them. The runner builds the network in ns-3, runs it and writes the results, without any C++. [tutorial.md](tutorial.md) tries each feature once.

```yaml
version: 0
name: hello
stop: 3s

switches:
  - name: s1
    program: p4sim:examples/p4src/hello/hello.json
    flow_table: p4sim:examples/p4src/hello/flowtable.txt

hosts: [h1, h2, h3]

links:
  - {from: h1, to: s1}
  - {from: h2, to: s1}
  - {from: h3, to: s1}

applications:
  - {type: udp-echo-server, host: h2, port: 9}
  - {type: udp-echo-client, host: h1, to: h2, port: 9, packets: 3, interval: 100ms, start: 1s}
```

Contents: [Running a scenario](#running-a-scenario) · [Values](#values) · [The keys](#the-keys): [top level](#top-level), [switches](#switches), [hosts](#hosts), [links](#links), [topology](#topology), [routing](#routing), [applications](#applications), [streams](#streams), [workloads](#workloads), [tcp](#tcp), [ecn](#ecn), [int](#int), [parallel](#parallel), [output](#output), [expect](#expect) · [Results](#results)

## Running a scenario

```
python3 contrib/p4sim-tools/python/p4sim_scenario.py run my.yaml
```

The tool converts the YAML file to JSON and runs the ns-3 program `p4sim-scenario` with it, from the ns-3 folder that contains `contrib/p4sim-tools` (or `--ns3 <folder>`, or `NS3_DIR`). It passes on what the runner says, with the name of the YAML file in its messages, and exits with the status of the runner (below), or with 130 after Ctrl-C. Its other commands:

| Command | What it does |
|---|---|
| `check FILE...` | checks files against the schema `schema/scenario-v0.schema.json` |
| `convert FILE [-o OUT]` | writes the scenario as JSON |
| `run FILE [--out DIR] [--no-build]` | runs it; `--out` instead of `output.dir` |
| `sweep FILE [--jobs N] [--dry-run] ...` | runs a scenario with each combination of values, and writes a summary of each run ([sweep.md](sweep.md)) |

Reading YAML needs PyYAML, the check against the schema jsonschema (`pip install pyyaml jsonschema`). Without jsonschema the tool leaves that check out, and the runner still checks the file. The tool reads YAML with the scalars of YAML 1.2: `12:34:56:78:9a:bc` is a string, not a number in base 60, and only `true` and `false` are booleans.

The runner reads JSON, and runs without Python too:

```
./ns3 run "p4sim-scenario --file=my.json"
./ns3 run "p4sim-scenario --file=my.json --check"     # only check it
```

| Option | Meaning |
|---|---|
| `--file` | the scenario (JSON) |
| `--base` | the folder that relative paths start from (default: the folder of the file) |
| `--out` | the folder of the results (default: `output.dir`) |
| `--check` | only read and check the file |

It exits with 0 when the scenario ran, 1 for a mistake in the scenario, 2 for a mistake on the command line, and 3 when the scenario ran and a check of [`expect`](#expect) does not hold. Each mistake is reported with its place in the file, for example:

```
p4sim-scenario: my.json: links[2].to: no switch or host named "s9"
p4sim-scenario: my.json: switches[0]: switch s1 has no link on port 1: the ports of a switch are numbered from 0 without gaps (links on ports 0, 2)
```

From C++, `P4Scenario` (`model/p4-scenario.h`) does the same: `Load()`, `Build()`, `Run()`.

## Values

| Kind | Form | Examples |
|---|---|---|
| name | a letter, then letters, digits, `_`, `.`, `-` | `s1`, `leaf-0` |
| time | a number and `s`, `ms`, `us` or `ns` | `3s`, `1.5ms`, `10us` |
| rate | a number and `bps`, `kbps`, `Mbps` or `Gbps` | `10Gbps`, `100Mbps` |
| path | absolute, relative to the folder of the scenario, or `p4sim:` and a path in the P4sim folder | `p4sim:examples/p4src/hello/hello.json` |
| MAC address | six bytes in hex | `"00:00:00:00:00:01"` (quote it in YAML) |

## The keys

### Top level

| Key | | Meaning |
|---|---|---|
| `version` | required | `0`, the version of this format |
| `name` | | the name of the scenario (default: `scenario`) |
| `description` | | free text |
| `stop` | required | when the simulation stops |
| `seed`, `run` | | the seed and run of ns-3's random numbers (default: 1 and 1) |
| `static_arp` | | each host knows the MAC addresses of the hosts in its network and of its gateway, so the P4 programs need not handle ARP, as in the p4lang tutorials (default: `true`) |
| `requires` | | `{p4sim: "3.0"}`: the oldest P4sim that runs the scenario; needs P4sim's version header (`ns3/p4sim-version.h`) |
| `switches` | required without `topology` | the switches, at least one |
| `hosts` | required without `topology` | the hosts, at least one |
| `link_defaults` | | `rate`, `delay` and `framing` of the links that do not set them |
| `links` | required without `topology` | the links |
| `topology` | | switches, hosts and links of a common shape, in place of `switches`, `hosts` and `links` |
| `routing` | | `ecmp` or `single-path`: the switches route IPv4 with the program of p4sim-tools (default: `ecmp` with `topology`, else none) |
| `applications` | | the applications |
| `streams` | | frames of the headers you choose that hosts send, and count where they arrive |
| `workloads` | | TCP flows between hosts, with sizes from a distribution, for a load of their links |
| `tcp` | | the TCP of the hosts: congestion control, segment size, timeouts, ECN |
| `ecn` | | with `routing`: the switches mark packets with CE from a depth of their queues on |
| `int` | | with `routing`: in-band network telemetry: the switches add their metadata to the packets of UDP flows, and report it to a collector |
| `parallel` | | a run with several threads |
| `output` | | the results to write |
| `expect` | | checks of the results, after the run |

### switches

| Key | | Meaning |
|---|---|---|
| `name` | required | its name; switches and hosts have different names |
| `arch` | | `v1model` (default), `psa` or `pna` |
| `program` | required without `routing` | the compiled P4 program (BMv2 JSON) |
| `flow_table` | | its flow table: `simple_switch_CLI` commands (default: none) |
| `attributes` | | more attributes of `ns3::P4SwitchNetDevice`, such as `{QueueBufferSize: 64, PipelineDelay: 500ns}` |

The runner checks each attribute: its name, and its value as ns-3 reads it.

A path that starts with `p4sim:` is in P4sim's folder, one that starts with `tools:` in the folder of p4sim-tools; others are relative to the scenario file.

### hosts

A host is a name, or a mapping:

| Key | | Meaning |
|---|---|---|
| `name` | required | its name |
| `ip` | | its address and the length of its prefix (default: `10.0.0.<i>/24` for the i-th host, up to 254) |
| `mac` | | its MAC address (default: `00:00:00:00:00:<i>` for the i-th host, in hex) |
| `gateway` | | `{ip, mac}`: its default gateway, in its network, and the gateway's MAC address |

A host has one link, to a switch. Its device has a queue of 100 packets, and in front of it ns-3's default queue disc, `FqCoDelQueueDisc`, as `Ipv4AddressHelper` gives a device: IPv4 packets wait in the queue disc while the queue of the device is full.

### links

| Key | | Meaning |
|---|---|---|
| `from`, `to` | required | the two ends: two switches, or a host and a switch |
| `from_port`, `to_port` | | the port of a switch end (default: the lowest free port, in the order of the links) |
| `rate` | | the data rate (default: `link_defaults`, else `10Gbps`) |
| `delay` | | the propagation delay (default: `link_defaults`, else `0s`) |
| `framing` | | `none` or `ethernet`: preamble, FCS, padding and interframe gap on the wire (default: `link_defaults`, else `none`) |

The links are P4sim's switched-Ethernet links (`SwitchedEthernetChannel`), full duplex. The ports of a switch are numbered from 0 without gaps.

### topology

A topology makes the switches, hosts and links of a common shape, for `routing`. The scenario leaves `switches`, `hosts` and `links` out; the runner writes those it made to `network.json` in the results.

```yaml
topology: {type: leaf-spine, spines: 2, leaves: 4, hosts_per_leaf: 2}
```

| `type` | Keys | Switches | Hosts |
|---|---|---|---|
| `star` | `hosts` (1 to 253) | `s1` | on ports 0, 1, ..., in `10.0.1.0/24` |
| `line` | `switches` (1 to 254), `hosts_per_switch` (default 1) | `s1` to `sN`, each linked to the next | of `s<n>` in `10.0.<n>.0/24`, on its first ports; then its port to the switch before it, then to the switch after it |
| `leaf-spine` | `spines`, `leaves` (1 to 254), `hosts_per_leaf` (1 to 253) | `spine1`, ..., then `leaf1`, ...; each leaf linked to each spine | of `leaf<n>` in `10.0.<n>.0/24`, on its first ports; then its ports to the spines in order; port `n-1` of a spine goes to `leaf<n>` |
| `fat-tree` | `k`, even, 2 to 62 | `core1` to `core(k/2)²`, `agg1`, ..., `edge1`, ..., by pod: a k-ary fat tree | k/2 on each edge switch; those of edge switch `e` of pod `p` (from 0) in `10.p.e.0/24` |

In a fat tree, edge switch `e` of pod `p` is `edge<p·k/2+e+1>`, with its hosts on ports 0 to k/2-1 and aggregation switch `a` of its pod on port k/2+a; aggregation switch `a` of pod `p` is `agg<p·k/2+a+1>`, with core switch `a·k/2+j+1` on port k/2+j; a core switch has pod `p` on port `p`.

The hosts are `h1`, `h2`, ... in the order of their switches. A host gets the address `.2`, `.3`, ... of the network of its switch and the gateway `.1` with the MAC address of its switch (below).

| Key | Meaning |
|---|---|
| `host_links` | `rate`, `delay` and `framing` of the links of the hosts (default: `link_defaults`) |
| `switch_links` | those of the links between switches (default: `link_defaults`) |
| `switch_attributes` | `attributes` of each switch |

### routing

With `routing`, the switches run [`p4/ipv4-router`](../p4/ipv4-router/ipv4-router.p4), a v1model IPv4 router, and the runner fills its tables: the switches leave `program` and `flow_table` out. It works with a `topology` and with switches, hosts and links written out.

- A switch forwards to its own hosts by their addresses (`/32`), and to the hosts of other switches by their networks, or by their addresses where hosts of other switches share the network.
- The routes follow the shortest paths, counted in links between switches. Where there are several next switches, `ecmp` spreads the flows over them by a hash of their addresses, protocol and ports (`ecmp_select` and `ecmp_nhop`). A group of `ecmp_nhop` has 16 entries for each next switch, in an order of each switch, so that the switches on a path choose independently: with the same order at each switch, a flow would take the same member everywhere, as all switches hash the same fields, and two of the four core switches of a fat tree with k = 4 would carry nothing. `single-path` takes one of them, chosen by the destination switch, so that the destinations spread over the paths.
- Switch `i` (from 0, in the order of the switches) has the MAC address `00:00:00:01:HH:LL` with `HHLL` = i+1 in hex. A switch sets the source MAC address of a packet to its own and the destination to that of the next switch or the host, and decreases the TTL; it drops a packet with TTL 1 or less, ARP, and IPv4 that it has no route for. Routing therefore needs `static_arp: true`, the default.

The runner writes the tables to `tables/<switch>.txt` in the results, as `simple_switch_CLI` commands, and the switches load them from there. With [`ecn`](#ecn), they start with `table_set_default ecn_threshold set_ecn_threshold <threshold>`.

The router counts the packets that leave each port, and their bytes as they entered the switch, in the counter `RouterEgress.port_tx` (index: the port), which [`output.counters`](#samples) can sample: `{name: port_tx, index: {max: 3}}` for ports 0 to 3.

### applications

The applications are those of ns-3. Each has `type`, `host` and `port`, and `start` (default: `0s`) and `stop` (default: the end of the simulation). A sender has `to`, the host it sends to.

| `type` | Further keys | ns-3 application |
|---|---|---|
| `udp-echo-server` | | `UdpEchoServer` |
| `udp-echo-client` | `to`, `packets`, `interval`, `size` | `UdpEchoClient` |
| `udp-server` | | `UdpServer`: counts lost packets by their sequence numbers |
| `udp-client` | `to`, `packets` (0: no limit), `interval`, `size` (12 or more) | `UdpClient` |
| `packet-sink` | `protocol` (`udp` or `tcp`, default `udp`) | `PacketSink` |
| `onoff` | `to`, `protocol`, `rate` (required), `size`, `bytes`, `on_time`, `off_time` | `OnOffApplication`; always on unless `on_time` and `off_time` say otherwise |
| `bulk-send` | `to`, `size`, `bytes` (0: no limit) | `BulkSendApplication` over TCP |

`size` is the payload of a packet (`PacketSize`; `SendSize` of `bulk-send`), `bytes` the most bytes to send (`MaxBytes`). A key that a scenario leaves out keeps the default of ns-3.

### streams

A stream is a series of frames that a host sends from its device, with the headers that the stream lists: Ethernet, VLAN, IPv4, UDP, VXLAN and headers of your own. Each host counts the frames of the streams that reach it; `streams.csv` has the result of each stream.

```yaml
streams:
  - name: tenant-a             # default: stream1, stream2, ...
    from: h1                   # the host that sends
    to: h3                     # the host whose addresses fill the destinations
    rate: 40Mbps               # or interval: 200us
    pattern: poisson           # or constant (default)
    size: 1000                 # bytes of a frame, its Ethernet header included
    start: 1s
    stop: 2s
    headers:
      - ethernet               # to the gateway of h1; the device of h1 writes it
      - ipv4                   # h1 to h3
      - udp: {src_port: {random: [49152, 65535]}}   # dst_port 4789 before vxlan
      - vxlan: {vni: 100}
      - ethernet: {src: "02:00:00:00:01:01", dst: "02:00:00:00:01:02"}
      - ipv4: {src: 192.168.1.1, dst: 192.168.1.2}
      - udp: {src_port: 5000, dst_port: 6000}
```

| Key | | Meaning |
|---|---|---|
| `name` | | its name (default: `stream<n>`, from 1) |
| `from` | required | the host that sends the frames |
| `to` | | the host whose MAC and IPv4 addresses are the defaults of the destination fields |
| `headers` | required | the headers of each frame, the outer `ethernet` header first |
| `size` | | the bytes of a frame, its Ethernet header included, without FCS: at most 1514 (default: the headers and the trailer); zeros fill the room between the headers and the trailer |
| `rate`, `interval` | one of them | the rate of the frames, or the time between two of them |
| `pattern` | | `constant` (default) or `poisson`: times between the frames from an exponential distribution, with the mean that `rate` or `interval` gives; stream n (from 0) draws them and the `random` values from ns-3's random streams 2n and 2n+1, so they depend only on `seed`, `run` and the place of the stream in the list |
| `packets` | | the most frames to send (default: no limit) |
| `start`, `stop` | | when the stream starts (default: `0s`) and stops (default: the end of the simulation) |

A header is its name, or its name and the values of some of its fields; the other fields get their defaults:

| Header | Fields (bits): defaults |
|---|---|
| `ethernet` | `dst` (48): the MAC address of `to`; `src` (48): of the sender; `type` (16): by the next header |
| `vlan` | `pcp` (3): 0; `dei` (1): 0; `vid` (12): required; `type` (16): by the next header |
| `ipv4` | `version` (4): 4; `ihl` (4): 5; `dscp` (6): 0; `ecn` (2): 0; `total_length` (16): of each frame; `identification` (16): the number of the frame; `flags` (3): 0; `fragment_offset` (13): 0; `ttl` (8): 64; `protocol` (8): by the next header; `checksum` (16): of each frame; `src` (32): the address of the sender; `dst` (32): of `to` |
| `udp` | `src_port` (16): 49152; `dst_port` (16): 4789 before `vxlan`, else required; `length` (16): of each frame; `checksum` (16): 0, none |
| `vxlan` | `flags` (8): 0x08; `reserved1` (24): 0; `vni` (24): required; `reserved2` (8): 0 |
| `custom` | `fields`: a list of `{name, bits, value}`, with `bits` 1 to 64 and `value` 0 by default; whole bytes in all |

`type` by the next header is 0x8100 before `vlan`, 0x0800 before `ipv4`, and 0x88b5 (the EtherType for local experiments) after the last header; `protocol` is 17 before `udp` and 253 (for experiments) after the last header. Before another header the stream gives them. A length or checksum that the stream gives stays as it is in all frames.

The device of the host writes the first `ethernet` header, as for any packet it sends: its `src` is the MAC address of the host, and `dst` and `type` are the same in all frames. `dst` is by default the MAC address of `to` when `to` is in the network of the sender or the sender has no gateway, else that of the sender's gateway.

A value is a whole number, a MAC or IPv4 address, or hex digits after `0x` (`0x88b5`). Instead of a value, a field (not in the first header) may change from frame to frame:

| Form | Values |
|---|---|
| `{increment: [first, last]}` | first in frame 0, then one more in each frame, and first again after last |
| `{random: [smallest, largest]}` | any of them, each as likely |
| `{list: [a, b, c]}` | the values in turn |

Each frame ends with a trailer of 20 bytes, by which the hosts count the frames: the number of the stream (32 bits, from 0), the number of the frame (32 bits, from 0), when it was sent in nanoseconds (64 bits), and `0x50345354` ("P4ST"). Each host reads the trailer of all frames that reach it, whatever their headers. Where the first IPv4 header of a stream goes to a host and a UDP header with a fixed destination port follows it, the runner opens a UDP socket on that port of the host, unless an application of the scenario listens there, so that the host does not answer each frame with ICMP "port unreachable"; where the port changes from frame to frame, the host answers, and `flows.csv` shows the ICMP packets. `flows.csv` leaves the frames of streams out.

The frames reach the P4 program as they are, and its parser decides what the switch reads of them. A program that forwards by the outer headers needs to parse only those: the rest passes as payload. [vxlan-leaf-spine.yaml](../examples/scenarios/vxlan-leaf-spine.yaml) sends VXLAN through the router of `routing`, which parses the outer Ethernet, IPv4 and UDP headers, forwards by the IPv4 destination and spreads the frames over the spines by their UDP ports; [custom-headers.yaml](../examples/scenarios/custom-headers.yaml) sends a VLAN tag and a header of its own through `hello.p4`, which parses only Ethernet.

A program that acts on a header must parse it: its parser selects the header by the value that the stream writes before it (EtherType, IP protocol or UDP port), and extracts its fields with the widths and in the order of the stream. The streams pack the fields most significant bit first, as P4 extracts them. The defaults before `vlan`, `ipv4` and `vxlan` are the standard values; before `custom`, the stream gives the value that the parser expects. Nothing checks that a stream and a parser agree: a frame that the parser reads otherwise goes where the program sends it, and `streams.csv` counts it as lost unless it reaches the host. [basic-tunnel.yaml](../examples/scenarios/basic-tunnel.yaml) shows both with P4sim's `basic_tunnel.p4`: a header of its own after the EtherType its parser selects is forwarded by its `dst_id`; the same header after another EtherType is not.

### workloads

A workload is a series of TCP flows between hosts: each flow is a connection that sends a number of bytes and closes. The sizes come from a distribution, and the flows start at random times, so that they fill a share of the links of the hosts. [`fct.csv`](#results) has a row for each flow: when it started and ended, and its slowdown.

```yaml
workloads:
  - name: web                 # default: workload1, workload2, ...
    cdf: web-search           # or size: 100000
    load: 0.5                 # half the rate of the link of each sender
    hosts: [h1, h2, h3, h4]   # default: all
    pattern: random           # or permutation, incast
    flows: 1000               # the most flows
    start: 10ms
    stop: 100ms
```

| Key | | Meaning |
|---|---|---|
| `name` | | its name (default: `workload<n>`, from 1) |
| `hosts` | | the hosts that send and receive, two or more (default: all) |
| `cdf`, `size` | one of them | the sizes of the flows: a distribution, or one size in bytes, 16 or more |
| `load` | required | above 0 and at most 1: the share of the link of each sender that its flows fill on average; with `incast`, of the link of `to` |
| `pattern` | | who sends to whom: `random` (default): each flow from a sender to any other host of the workload; `permutation`: each host sends to one other host and receives from one, the same in the whole run; `incast`: all other hosts send a flow to `to` at once |
| `to` | with `incast` | the host that all flows go to |
| `port` | | the TCP port of the receivers (default: 7000 + n, for workload n from 0) |
| `flows` | | the most flows (default: no limit) |
| `start`, `stop` | | no flow starts before `start` (default: `0s`) or at or after `stop` (default: the end of the simulation) |

The flows of a sender (with `incast`, the rounds) start at the times of a Poisson process: the times between two are exponential, with the mean that gives the load, the mean size × 8 / (`load` × the rate of the link). The sizes, times and peers come from ns-3's random streams 2²⁰ + 4n, 2²⁰ + 4n + 1 and 2²⁰ + 4n + 2 for workload n, so they depend only on `seed`, `run` and the place of the workload in the list. The runner makes all flows before the run.

`cdf` names a distribution of p4sim-tools, in [`cdf/`](../cdf):

| Name | Flows of | Mean |
|---|---|---|
| `web-search` | the web search cluster in the DCTCP paper (Alizadeh et al., SIGCOMM 2010) | 1.7 MB |
| `data-mining` | the data mining cluster in the VL2 paper (Greenberg et al., SIGCOMM 2009) | 12.7 MB |

Both are the files `DCTCP_CDF` and `VL2_CDF` of [datacenter/empirical-traffic-gen](https://github.com/datacenter/empirical-traffic-gen) (Apache-2.0), as pFabric and later work use them. A `cdf` with a `.` in it is a path to a file of your own, such as `./sizes.txt`: on each line a size in bytes and the share of the flows of that size or less, and `#` starts a comment.

```
# bytes  probability
0        0
10000    0.5
1e6      1
```

Neither the sizes nor the probabilities decrease, and the last probability is 1. Between two points the sizes are uniform; the first point is one size with its probability.

A flow is a TCP connection from a port of the sender to `port` of the receiver. Its first 16 bytes say which flow it is (its number, its size, and `0x50344c46`, "P4FL"), the other bytes are zeros. The flow time (`fct_ns`) runs from when the sender opens the connection until the last byte reaches the receiver, with the handshake. `ideal_ns` is the time of the flow alone in the network: three times the delay of its path one way (SYN, SYN-ACK, data; the delays of the links and `PipelineDelay` of the switches), its first packet on each link, and its other packets at the rate of the slowest link, each with the headers of TCP, IPv4 and Ethernet, and the framing of the link. It leaves out the SYN and SYN-ACK on the links, and slow start. `slowdown` is `fct_ns` / `ideal_ns`. The path is one with the fewest links, then the shortest delay; with ECMP, the paths of a leaf-spine network or a fat tree have the same links and delays.

[dctcp-web-search.yaml](../examples/scenarios/dctcp-web-search.yaml) runs the web search workload over a leaf-spine network with DCTCP.

### tcp

The TCP of all hosts, for workloads and TCP applications. A key that the scenario leaves out keeps the default of ns-3. The runner sets the defaults for the run, and puts back the values they had after it.

| Key | Meaning |
|---|---|
| `congestion` | `newreno`, `cubic`, `dctcp` or `bbr` (default: ns-3's, `cubic`) |
| `segment_size` | the bytes of data in a segment, at most 1448 (default: ns-3's, 536) |
| `min_rto` | the shortest retransmission timeout (default: ns-3's, `1s`) |
| `delayed_ack` | how long a receiver holds the ACK of a lone segment, or `false` for an ACK for each segment (default: ns-3's, `200ms`, and an ACK for every second segment) |
| `ecn` | `true`: ECN with `newreno`, `cubic` or `bbr` (default: ns-3's, `false`); `dctcp` uses ECN always |

`min_rto` must be longer than `delayed_ack`: a sender with a window of one segment waits for its ACK, which the receiver holds until the delayed ACK times out, so the sender would retransmit the segment each time and stay at one segment. For a short `min_rto`, as in data centers, give `delayed_ack: false` or a shorter time. A lost SYN or SYN-ACK waits for ns-3's `ConnTimeout`, 3 s.

1448 bytes fill an Ethernet frame of 1514 bytes with TCP (32 bytes with its timestamps), IPv4 (20) and Ethernet (14).

### ecn

```yaml
ecn: {threshold: 20}
```

With `routing`, the router of p4sim-tools marks a packet that is ECN-capable (ECT(0) or ECT(1)) with CE when `threshold` packets or more wait in the queue of its port as it enters (`enq_qdepth` of v1model), as the switches of DCTCP do. `threshold` is 1 to 524287. Without `ecn`, the router marks nothing. The hosts send ECN-capable packets with `tcp.congestion: dctcp` or `tcp.ecn: true`.

### int

```yaml
int:
  collector: h8                           # the host that gets the reports
  flows:                                  # the UDP flows to watch
    - {from: h1, to: h5, port: 5000}      # by sender, receiver and UDP destination port
  max_hops: 8                             # default: 8, the most
  port: 32766                             # the UDP port of the reports (default)
```

With `int`, the switches of `routing` run [`p4/ipv4-router-int`](../p4/ipv4-router-int/ipv4-router-int.p4) in place of `p4/ipv4-router`: the same routes, ECMP and ECN marking, with in-band network telemetry (INT-MD over UDP, after the INT dataplane specification 2.1, as in P4sim's `examples/p4src/int`).

- The switch of the sender, the INT source, adds the INT headers to each packet of a watched flow, behind its UDP header, and marks it with DSCP 0x17.
- Each switch on the path, the source included, adds its metadata, 16 bytes: its switch ID (switch `i`, from 0, has ID i+1), the ports the packet came in and went out on, its hop latency (from its ingress to its egress, in nanoseconds: the time in the switch and in its queue) and its queue and the packets that stayed in the queue. After `max_hops` switches, the others add nothing.
- The switch of the receiver, the INT sink, removes the INT headers and gives the packet its DSCP back, so that the receiver gets it as it was sent. It sends a report to the collector: the packet as it arrived, with the metadata of the switches and its own, in a UDP datagram from 0.0.0.0 to the collector's address and `port`. The reports take one path, which `single-path` would take, and leave the sink through the port towards the collector, so they compete with the traffic on the way.
- The collector, an application on the `collector` host (`P4IntCollector`, `model/p4-int-collector.h`), writes a row of [`int.csv`](#results) for each switch of each report.

The flows are UDP (applications or streams) whose UDP checksum is 0, as ns-3 sends them: a switch that changes the length of a packet does not update its UDP checksum. The program takes every UDP packet with DSCP 0x17 for one with its INT headers, so the hosts should not send that DSCP themselves.

The sink cannot measure its own hop latency and queue for the packet: its report leaves through another port than the packet, at once. In `int.csv` its row has its ports, and its latency and queue are empty. [`output.queue_depth`](#samples) samples the queues of the ports to the hosts.

### parallel

| Key | Meaning |
|---|---|
| `threads` | runs the scenario with that many threads of Unison's multithreaded simulator (default: 0, none); needs an ns-3 of Unison configured with `--enable-mtp` |
| `lookahead` | a link with a shorter delay keeps its two ends in one system (default: `0s`: any delay above 0 cuts) |

The runner partitions the network with P4sim's `P4MtpHelper::Partition(lookahead, P2P_AND_ETHERNET_LINKS)`. `output.flows` is false then; `streams.csv` works with threads.

A run with threads gives the results of a run without them, except where events happen at the same time: their order may differ. Two packets that reach a full queue at the same time are an example: which one is dropped depends on that order. Senders that start at the same instant and send at multiples of one interval cause such ties; start one of them a little later, as [two-switches.yaml](../examples/scenarios/two-switches.yaml) does. TCP flows of workloads meet at queues at the same nanosecond now and then, a segment and an ACK say: with threads, their flows, sizes, starts and bytes are the same, and their end times may differ a little. The packets after such a tie find other queues, so the samples of `queue_depth.csv`, `counters.csv` and `registers.csv` and the hop latencies and queues of `int.csv` may differ too; the times of the samples and the paths of the reports do not.

### output

| Key | Meaning |
|---|---|
| `dir` | the folder of the results, relative to the folder the runner runs in (default: `p4sim-results/<name>`) |
| `pcap` | `true` for a pcap file of each host, or a list of hosts (default: none) |
| `flows` | `flows.csv` (default: `true`; `false` with `parallel.threads`, as the hosts of all threads would share one table) |
| `queues` | `queues.csv` (default: `false`); needs a P4sim with the queue traces of the switches |
| `queue_depth` | `queue_depth.csv`: the packets and bytes waiting at each port of the switches, every interval ([samples](#samples)); needs the queue traces |
| `counters` | `counters.csv`: counters of the P4 programs, every interval ([samples](#samples)) |
| `registers` | `registers.csv`: registers of the P4 programs, every interval ([samples](#samples)) |

#### samples

```yaml
output:
  queue_depth: {every: 100us}                 # each port of each switch
  counters:
    every: 1ms
    names: [{name: port_tx, index: {max: 3}}] # ports 0 to 3 of ipv4-router
    switches: [leaf1, leaf2]                  # default: all
  registers:
    every: 10ms
    names: [MyEgress.max_qdepth]              # all its indexes
```

| Key | Meaning |
|---|---|
| `every` | the time between two samples: the runner samples at `every`, 2 × `every`, ... before the end of the simulation |
| `switches` | the switches to sample (default: all) |
| `names` | `counters`, `registers`: the counters or registers to read: a name as in the BMv2 JSON of the program, such as `MyEgress.max_qdepth`, or its end after a dot, such as `max_qdepth`; all its indexes, or `{name, index}` with an index or `{min, max}` |

A sample of `queue_depth` has a row for each port of a switch: the packets waiting for it in all its queues at that time and their bytes (`packets`, `bytes`), and the most that waited since the sample before (`max_packets`, `max_bytes`), so that a sample misses no peak between two. The bytes of a packet are its length as it entered the switch, as in `queues.csv`. It follows the queue traces of P4sim, as `queues.csv` does, but writes a row per port and interval instead of one per packet.

The runner reads counters and registers through P4sim's `P4RuntimeApi`, as a controller would. A direct counter, which counts the entries of a table, has no indexes and cannot be sampled. A sample is taken in the context of the switch, so with `parallel.threads` it runs in the thread of the switch, between its packets.

The class `P4SwitchSampler` (`model/p4-sampler.h`) does this for a switch, in programs of C++ as well.

### expect

Checks of the results, after the run. Each check reads one file of the [results](#results), takes the rows that `where` picks, and checks their number or the values of their columns:

```yaml
expect:
  - {in: streams, where: {name: tenant-c}, lost_packets: 0}
  - {in: streams, where: {to: h3}, rows: 2, lost_packets: {min: 1}}
  - {in: queues, where: {event: drop}, switch: leaf2, port: 0}
```

| Key | Meaning |
|---|---|
| `in` | the results file without `.csv`: `apps`, `flows`, `streams`, `queues`, `queue_depth`, `counters`, `registers`, `int` or `fct` |
| `where` | the rows whose columns have these values (default: all rows) |
| `rows` | the number of these rows |
| a column of the file | its value in each of these rows, or its mean, median, sum or a percentile over them |

A value is a number, a text, or a range `{min: ..., max: ...}` with one or both ends. A number matches a cell with that number, a text a cell with that text. An empty cell, such as what a server sent in `apps.csv`, matches no number. A check of a column holds when each of its rows has the value, and does not hold when there are no rows.

Over the rows, a column takes `mean`, `median`, `sum`, and percentiles such as `p99` or `p99.9` (above 0 and below 100, by nearest rank), each with a number or a range, next to `min` and `max` for each row. These skip empty cells, such as the end of a flow that did not end, and do not hold when no cell has a number:

```yaml
  - {in: fct, where: {size_bytes: {max: 100000}}, slowdown: {p99: {max: 10}, median: {max: 2}}}
```

The runner checks the keys before the run: the file must be written (`flows` needs `output.flows`, `queues` needs `output.queues: true`, `streams` needs streams, `fct` needs workloads), and the columns must be those of the file. After the run, it says how many checks hold and why the others do not, and exits with 3 if one does not hold:

```
expect: 4 of 5 checks hold
  expect[1] streams.csv where to = h3: lost_packets is 0 in stream 1, expected at least 1
```

The example scenarios check what they show this way, and [`test/run-tests.sh`](../test/run-tests.sh) runs them.

## Results

The runner writes into the output folder:

| File | Contents |
|---|---|
| `scenario.json` | the scenario as it ran (`p4sim_scenario.py run` adds the YAML file as `scenario.yaml`) |
| `network.json` | with `topology`: the switches, hosts and links it made, in the format of the scenario |
| `tables/<switch>.txt` | with `routing`: the tables of each switch |
| `run.json` | the versions of P4sim and ns-3, seed, run, stop time and threads |
| `apps.csv` | each application: packets and bytes it sent and received, and the packets `udp-server` lost |
| `flows.csv` | each IPv4 flow between the hosts: packets, loss and delay |
| `streams.csv` | with `streams`: each stream: frames, loss, reordering and delay |
| `queues.csv` | each packet that entered, left or was dropped from the output queues of a switch |
| `queue_depth.csv` | with `output.queue_depth`: each port of the switches at each sample: the packets and bytes waiting, and the most since the sample before |
| `counters.csv` | with `output.counters`: each index of the counters at each sample: packets and bytes |
| `registers.csv` | with `output.registers`: each index of the registers at each sample: its value |
| `int.csv` | with `int`: each switch of each report of the collector |
| `fct.csv` | with `workloads`: each flow: when it started and ended, and its slowdown |
| `<host>.pcap` | the frames of a host |

`apps.csv` has one row per application, in the order of the scenario: `app` (its number, from 0), `type`, `host`, `to`, `port`, `start_ns`, `stop_ns`, the packets and bytes it sent and received (`tx_packets`, `tx_bytes`, `rx_packets`, `rx_bytes`), and `lost`, the packets that a `udp-server` lost. It leaves a cell empty where an application does not count: a server does not count what it sends.

`flows.csv` has one row per flow, in the order the flows appeared: `flow` (its number, from 0), `src_host`, `dst_host`, `src`, `dst`, `protocol`, `src_port`, `dst_port`, the IPv4 packets and bytes (headers included) sent and received (`tx_packets`, `tx_bytes`, `rx_packets`, `rx_bytes`), `lost_packets` (sent minus received by the end of the simulation: let senders stop before it), the mean, shortest and longest delay and the mean jitter in nanoseconds (`delay_mean_ns`, `delay_min_ns`, `delay_max_ns`, `jitter_mean_ns`), and when the first packet was sent and the last one arrived (`first_tx_ns`, `last_rx_ns`). The runner logs the packets where the hosts send them (`SendOutgoing` of `Ipv4L3Protocol`) and receive them (`LocalDeliver`), and matches them by addresses, protocol and IPv4 identification, which P4 programs keep. ns-3's flow monitor cannot measure through P4 switches: it marks packets with a packet tag, and a P4 switch sends a new packet without it.

`streams.csv` has one row per stream: `stream` (its number, from 0), `name`, `from`, `to`, the frames and bytes sent and received (`tx_packets`, `tx_bytes`, `rx_packets`, `rx_bytes`, with their Ethernet headers), `lost_packets` (sent minus received by the end of the simulation), `reordered_packets` (frames that arrived after a later frame of the stream), the mean, shortest and longest delay and the mean jitter in nanoseconds (`delay_mean_ns`, `delay_min_ns`, `delay_max_ns`, `jitter_mean_ns`), and when the first frame was sent and when the last one arrived (`first_tx_ns`, `last_rx_ns`). A frame counts as sent when the host sends it, even if the queue of its device drops it; a frame that reaches several hosts (to a broadcast address) counts once at each.

`queues.csv` has one row per event: `time_ns`, `switch`, `event` (`enqueue`, `dequeue` or `drop`), `port`, `queue` (on dequeue), `bytes` (of the packet), `queue_depth` and `port_backlog` (the packets in its queue and at its port), `sojourn_ns` (the time it spent in the queues), and `packet` and `copy` (BMv2's packet and copy id). These are the traces `QueueEnqueue`, `QueueDequeue` and `QueueDrop` of `P4SwitchNetDevice`: v1model and PSA switches without `EnableVoqFabric`, and PNA.

`queue_depth.csv` (`time_ns,switch,port,packets,bytes,max_packets,max_bytes`), `counters.csv` (`time_ns,switch,counter,index,packets,bytes`) and `registers.csv` (`time_ns,switch,register,index,value`, the value in decimal) have one row per sample and port or index, in the order of time, then of the switches; [samples](#samples) says how they are taken.

`int.csv` has a row for each switch of each report, in the order the collector got them: `time_ns` (when the collector got the report), `report` (its number, from 0), `flow` (its number in `int.flows`, from 0), `from`, `to`, `hop` (from 0, the source), `switch`, `ingress_port`, `egress_port`, `hop_latency_ns`, `queue` and `queue_packets` (the packets that stayed in the queue as the packet left it, `deq_qdepth`). The last switch, the sink, has empty `hop_latency_ns`, `queue` and `queue_packets` ([int](#int) says why). A report has fewer rows than switches on the path when `max_hops` ran out.

`fct.csv` has one row per flow of the workloads, in the order they start: `flow` (its number, from 0), `workload`, `from`, `to`, `size_bytes`, `start_ns`, `end_ns` (when its last byte arrived; empty if it did not), `fct_ns`, `ideal_ns`, `slowdown` (three decimals) and `rx_bytes` (the bytes that arrived). [workloads](#workloads) says what each means.
