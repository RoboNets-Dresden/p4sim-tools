# Scenario files

A scenario file describes a whole P4sim experiment: the P4 switches with their programs and flow tables, the hosts, the links between them, the applications on the hosts, and the results to write. The runner builds the network in ns-3, runs it and writes the results, without any C++.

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

## Running a scenario

```
python3 contrib/p4sim-tools/python/p4sim_scenario.py run my.yaml
```

The tool converts the YAML file to JSON and runs the ns-3 program `p4sim-scenario` with it, from the ns-3 folder that contains `contrib/p4sim-tools` (or `--ns3 <folder>`, or `NS3_DIR`). Its other commands:

| Command | What it does |
|---|---|
| `check FILE...` | checks files against the schema `schema/scenario-v0.schema.json` |
| `convert FILE [-o OUT]` | writes the scenario as JSON |
| `run FILE [--out DIR] [--no-build]` | runs it; `--out` instead of `output.dir` |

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

It exits with 0 when the scenario ran, 1 for a mistake in the scenario, and 2 for a mistake on the command line. Each mistake is reported with its place in the file, for example:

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
| `requires` | | `{p4sim: "2.4"}`: the oldest P4sim that runs the scenario; needs P4sim's version header (`ns3/p4sim-version.h`) |
| `switches` | required without `topology` | the switches, at least one |
| `hosts` | required without `topology` | the hosts, at least one |
| `link_defaults` | | `rate`, `delay` and `framing` of the links that do not set them |
| `links` | required without `topology` | the links |
| `topology` | | switches, hosts and links of a common shape, in place of `switches`, `hosts` and `links` |
| `routing` | | `ecmp` or `single-path`: the switches route IPv4 with the program of p4sim-tools (default: `ecmp` with `topology`, else none) |
| `applications` | | the applications |
| `parallel` | | a run with several threads |
| `output` | | the results to write |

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

A host has one link, to a switch.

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
- The routes follow the shortest paths, counted in links between switches. Where there are several next switches, `ecmp` spreads the flows over them by a hash of their addresses, protocol and ports (`ecmp_select` and `ecmp_nhop`); `single-path` takes one of them, chosen by the destination switch, so that the destinations spread over the paths.
- Switch `i` (from 0, in the order of the switches) has the MAC address `00:00:00:01:HH:LL` with `HHLL` = i+1 in hex. A switch sets the source MAC address of a packet to its own and the destination to that of the next switch or the host, and decreases the TTL; it drops a packet with TTL 1 or less, ARP, and IPv4 that it has no route for. Routing therefore needs `static_arp: true`, the default.

The runner writes the tables to `tables/<switch>.txt` in the results, as `simple_switch_CLI` commands, and the switches load them from there.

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

### parallel

| Key | Meaning |
|---|---|
| `threads` | runs the scenario with that many threads of Unison's multithreaded simulator (default: 0, none); needs an ns-3 of Unison configured with `--enable-mtp` |
| `lookahead` | a link with a shorter delay keeps its two ends in one system (default: `0s`: any delay above 0 cuts) |

The runner partitions the network with P4sim's `P4MtpHelper::Partition(lookahead, P2P_AND_ETHERNET_LINKS)`. `output.flows` is false then.

A run with threads gives the results of a run without them, except where events happen at the same time: their order may differ. Two packets that reach a full queue at the same time are an example: which one is dropped depends on that order. Senders that start at the same instant and send at multiples of one interval cause such ties; start one of them a little later, as [two-switches.yaml](../examples/scenarios/two-switches.yaml) does.

### output

| Key | Meaning |
|---|---|
| `dir` | the folder of the results, relative to the folder the runner runs in (default: `p4sim-results/<name>`) |
| `pcap` | `true` for a pcap file of each host, or a list of hosts (default: none) |
| `flows` | `flows.csv` (default: `true`; `false` with `parallel.threads`, as the hosts of all threads would share one table) |
| `queues` | `queues.csv` (default: `false`); needs a P4sim with the queue traces of the switches |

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
| `queues.csv` | each packet that entered, left or was dropped from the output queues of a switch |
| `<host>.pcap` | the frames of a host |

`apps.csv` leaves a cell empty where an application does not count: a server does not count what it sends.

`flows.csv` has one row per flow (addresses, protocol and ports), in the order the flows appeared, with the IPv4 packets and bytes (headers included) sent and received, `lost_packets` (sent minus received by the end of the simulation: let senders stop before it), and the mean, shortest and longest delay and the mean jitter in nanoseconds. The runner logs the packets where the hosts send them (`SendOutgoing` of `Ipv4L3Protocol`) and receive them (`LocalDeliver`), and matches them by addresses, protocol and IPv4 identification, which P4 programs keep. ns-3's flow monitor cannot measure through P4 switches: it marks packets with a packet tag, and a P4 switch sends a new packet without it.

`queues.csv` has one row per event (`enqueue`, `dequeue`, `drop`) with the time, the switch, the port, the queue (on dequeue), the bytes of the packet, the packets in its queue and at its port, the time it spent in the queues, and BMv2's packet and copy id. These are the traces `QueueEnqueue`, `QueueDequeue` and `QueueDrop` of `P4SwitchNetDevice`: v1model and PSA switches without `EnableVoqFabric`, and PNA.
