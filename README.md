# p4sim-tools

Tools for [P4sim](https://github.com/RoboNets-Dresden/p4sim) experiments in ns-3: run a whole experiment from one scenario file, generate topologies with their routes, send custom-header and tunnelled traffic, run data-center workloads with their flow completion times, and sweep a scenario over values of its parameters.

This repository is at an early stage. Its first milestone is "one file, one P4 experiment":

- [x] a scenario file (YAML) that describes switches, P4 programs, flow tables, hosts, links, applications and the results to write, and a runner that builds and runs it in ns-3 without any C++ ([doc/scenario.md](doc/scenario.md));
- [x] topologies (line, star, leaf-spine, fat tree) with IPv4 routes, ECMP or single paths, for a reference P4 router ([doc/scenario.md](doc/scenario.md#topology));
- [x] a traffic generator for Ethernet, VLAN, IPv4, UDP, VXLAN and custom headers, with fixed, incrementing and random fields, constant and Poisson rates, and loss, reordering and delay per stream ([doc/scenario.md](doc/scenario.md#streams));
- [x] example scenarios that check their own results ([doc/scenario.md](doc/scenario.md#expect)), tested in CI on ns-3.39, ns-3.49 and Unison 3.39.

The second milestone is data-center experiments. Done so far:

- [x] workloads of TCP flows with the web search and data mining sizes, the flow completion time and slowdown of each flow, DCTCP and other TCP settings, ECN marking in the reference router, and percentiles in `expect` ([doc/scenario.md](doc/scenario.md#workloads));
- [x] telemetry: the packets and bytes at each port of the switches, and counters and registers of their P4 programs, every interval ([doc/scenario.md](doc/scenario.md#samples)); in-band network telemetry (INT-MD) in the reference router, with a collector that writes each switch of each report ([doc/scenario.md](doc/scenario.md#int));
- [x] sweeps: one command runs a scenario with each combination of values, several at a time, and writes a table with the values and a summary of the results of each run ([doc/sweep.md](doc/sweep.md)).

## A scenario

```yaml
version: 0
name: hello
stop: 3s

switches:
  - name: s1
    program: p4sim:examples/p4src/hello/hello.json
    flow_table: p4sim:examples/p4src/hello/flowtable.txt

hosts: [h1, h2, h3]          # 10.0.0.1/24, 00:00:00:00:00:01, ...

links:
  - {from: h1, to: s1}       # port 0 of s1
  - {from: h2, to: s1}       # port 1
  - {from: h3, to: s1}       # port 2

applications:
  - {type: udp-echo-server, host: h2, port: 9}
  - {type: udp-echo-client, host: h1, to: h2, port: 9, packets: 3, interval: 100ms, start: 1s}

output:
  pcap: [h1]
```

```
$ python3 contrib/p4sim-tools/python/p4sim_scenario.py run --no-build my.yaml
scenario hello: 1 switches, 3 hosts, 3 links, 2 applications, 3 s (P4sim 2.4.0+dev)
P4 switch 1 thrift port: 9090

  #  application                       sent  received      lost
  0  udp-echo-server h2                    -         3         -
  1  udp-echo-client h1 -> h2              3         3         -

results in p4sim-results/hello: h1.pcap scenario.json run.json apps.csv flows.csv
$ cut -d, -f2,3,9,11,13,14 p4sim-results/hello/flows.csv
src_host,dst_host,tx_packets,rx_packets,lost_packets,delay_mean_ns
h1,h2,3,3,0,228
h2,h1,3,3,0,228
```

`flows.csv` gives the loss and delay of each flow, `queues.csv` each packet in the queues of the switches. [doc/scenario.md](doc/scenario.md) describes all keys and results.

A scenario can check its results: the runner reads them after the run, says which checks do not hold, and exits with 3 if one does not.

```yaml
expect:
  - {in: apps, where: {type: udp-echo-client}, rx_packets: 3}      # every reply comes back
  - {in: flows, lost_packets: 0, delay_mean_ns: {max: 30000}}
```

A scenario can name a shape instead of its switches, hosts and links; the switches then run a reference IPv4 router whose tables the runner fills, with ECMP where there are several shortest paths:

```yaml
topology: {type: leaf-spine, spines: 2, leaves: 3, hosts_per_leaf: 2}   # h1..h6, 10.0.<leaf>.0/24
routing: ecmp
```

## Examples

Each example checks what it shows with `expect`; each run of an example sweep checks its own.

| Scenario | What it shows |
|---|---|
| [hello.yaml](examples/scenarios/hello.yaml) | P4sim's example p4-hello: three hosts on a switch that forwards by MAC address |
| [two-switches.yaml](examples/scenarios/two-switches.yaml) | a 10 Mbps link between two switches: loss and delay per flow, and the queues of the switches |
| [l3-routers.yaml](examples/scenarios/l3-routers.yaml) | P4sim's example p4-l3-router: three P4 routers, hosts in their own networks with gateways |
| [leaf-spine.yaml](examples/scenarios/leaf-spine.yaml) | a leaf-spine network from `topology`, with ECMP over both spines |
| [fat-tree.yaml](examples/scenarios/fat-tree.yaml) | a fat tree with k = 4: delays within an edge switch, a pod, and between pods |
| [vxlan-leaf-spine.yaml](examples/scenarios/vxlan-leaf-spine.yaml) | VXLAN between the hosts of a leaf-spine network: loss and delay of each tenant's stream |
| [custom-headers.yaml](examples/scenarios/custom-headers.yaml) | a VLAN tag and headers of your own through `hello.p4`, at a constant rate and as Poisson traffic |
| [basic-tunnel.yaml](examples/scenarios/basic-tunnel.yaml) | P4sim's `basic_tunnel.p4`: a header of its own that the parser reads is forwarded by its fields, one it does not read is not |
| [dctcp-web-search.yaml](examples/scenarios/dctcp-web-search.yaml) | the web search workload at half load over a leaf-spine network, with DCTCP and ECN marking: the flow completion time and slowdown of each flow |
| [int-leaf-spine.yaml](examples/scenarios/int-leaf-spine.yaml) | two tenants congest a link of a leaf-spine network; INT shows which spine and port |

| Sweep | What it shows |
|---|---|
| [dctcp-cubic.yaml](examples/sweeps/dctcp-cubic.yaml) | the web search workload with DCTCP and with Cubic, at two loads and with two runs of the random numbers each: 8 runs, 4 at a time, and the slowdown and lost packets of each in `sweep.csv` |

## Install

p4sim-tools is an ns-3 module, like P4sim. Clone it next to P4sim and enable it:

```
cd ns-3
git clone https://github.com/RoboNets-Dresden/p4sim-tools.git contrib/p4sim-tools
./ns3 configure --enable-examples --enable-tests      # or with --enable-modules="p4sim;p4sim-tools"
./ns3 build p4sim-scenario
pip install pyyaml jsonschema                         # for YAML files
```

It needs P4sim on ns-3.39 to 3.49, and JsonCpp, which P4sim needs too. `output.queues` needs a P4sim with the queue traces of the switches; the runner tells when the P4sim is older. `parallel.threads` needs an ns-3 of Unison configured with `--enable-mtp`.

## Tests

```
./test.py -s p4sim-tools                                  # the runner, in ns-3
contrib/p4sim-tools/test/run-tests.sh                     # the runner, the examples and sweeps with their checks
python3 -m unittest discover -s contrib/p4sim-tools/python/tests   # the Python tool
```

With Unison's `--enable-mtp`, `run-tests.sh` also runs each example with 2 threads and compares the results with those of the run without threads.

CI ([.github/workflows/ns3.yml](.github/workflows/ns3.yml)) builds P4sim's Docker image with ns-3.39, ns-3.49 and Unison 3.39, at the commit of P4sim in `P4SIM_REF`, and runs [test/ci.sh](test/ci.sh) in it: the build of p4sim-tools without warnings, then `run-tests.sh`. The same runs on your machine in an image of P4sim's Dockerfile:

```
docker run --rm -v "$PWD:/src:ro" <image of P4sim> bash /src/test/ci.sh
```

## Layout

| Folder | Contents |
|---|---|
| `model/` | `P4Scenario`: reads, builds and runs a scenario; `P4TrafficSender` and `P4TrafficReceiver`: the streams; `P4FlowSender`, `P4FlowReceiver` and `P4FlowSizeCdf`: the flows of the workloads |
| `runner/` | the ns-3 program `p4sim-scenario` |
| `python/` | `p4sim_scenario.py`: checks, converts and runs YAML scenarios, and sweeps of them |
| `schema/` | the JSON Schema of the scenario format |
| `p4/` | `ipv4-router`, the P4 program of `routing`, and its BMv2 JSON (`p4c-bm2-ss --arch v1model`) |
| `examples/scenarios/`, `examples/sweeps/` | example scenarios and sweeps |
| `cdf/` | the distributions of flow sizes for `workloads`, from [datacenter/empirical-traffic-gen](https://github.com/datacenter/empirical-traffic-gen) (Apache-2.0) |
| `doc/` | documentation |
| `test/` | the tests of the module; `run-tests.sh`: the tests and the examples; `ci.sh`: the tests in P4sim's Docker image |

## License

Apache License 2.0, as P4sim. See [LICENSE](LICENSE).
