# p4sim-tools

[![ns-3](https://github.com/RoboNets-Dresden/p4sim-tools/actions/workflows/ns3.yml/badge.svg?branch=main)](https://github.com/RoboNets-Dresden/p4sim-tools/actions/workflows/ns3.yml?query=branch%3Amain)
[![Python](https://github.com/RoboNets-Dresden/p4sim-tools/actions/workflows/python.yml/badge.svg?branch=main)](https://github.com/RoboNets-Dresden/p4sim-tools/actions/workflows/python.yml?query=branch%3Amain)

Tools for [P4sim](https://github.com/RoboNets-Dresden/p4sim) experiments in ns-3. A scenario file describes a whole experiment, and a runner builds and runs it in ns-3 without any C++: the P4 switches with their programs and flow tables, or a topology whose routes the runner fills; the hosts and their traffic; the results to write; and checks of the results. One more file sweeps a scenario over values of its parameters.

## Features

- **Scenarios**: P4 switches (v1model, PSA or PNA) with their programs and flow tables, hosts, links, ns-3 applications and the results to write, in one YAML or JSON file that a JSON Schema describes; a mistake is reported with its place in the file ([doc/scenario.md](doc/scenario.md)).
- **Topologies and routing**: line, star, leaf-spine and fat tree, with the IPv4 routes of a reference P4 router filled in, over ECMP or single paths ([topology](doc/scenario.md#topology), [routing](doc/scenario.md#routing)).
- **Traffic generator**: streams of frames with Ethernet, VLAN, IPv4, UDP, VXLAN and headers of your own, with fixed, incrementing, random or listed fields, at a constant rate or as Poisson traffic; the loss, reordering and delay of each stream ([streams](doc/scenario.md#streams)).
- **Data-center workloads**: TCP flows with the sizes of the web search and data mining workloads, at a load of the links, between random pairs, as a permutation or as incast; the completion time and slowdown of each flow; DCTCP and other TCP settings, and ECN marking in the reference router ([workloads](doc/scenario.md#workloads)).
- **Telemetry**: each packet in the queues of the switches; samples of the queues of each port, and of counters and registers of the P4 programs; in-band network telemetry (INT-MD) with a collector that writes each switch of each report ([output](doc/scenario.md#output), [int](doc/scenario.md#int)).
- **Checks**: a scenario can check its own results, row by row or by their mean, median or percentiles; the runner exits with 3 when a check does not hold, so a scenario is also a test ([expect](doc/scenario.md#expect)).
- **Sweeps**: one command runs a scenario with each combination of values, several runs at a time, and writes a table with the values and a summary of the results of each run ([doc/sweep.md](doc/sweep.md)).
- **Threads**: with one key, a scenario runs on the multithreaded simulator of Unison for ns-3, with the results of a run without threads but for the order of events at the same time ([parallel](doc/scenario.md#parallel)).
- **Results to keep**: each run writes the scenario as it ran, the versions of P4sim and ns-3, and its results as CSV files that pandas, R or a spreadsheet read as they are ([results](doc/scenario.md#results)).

[doc/tutorial.md](doc/tutorial.md) tries each of them in a Docker image of P4sim.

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
scenario hello: 1 switches, 3 hosts, 3 links, 2 applications, 3 s (P4sim 3.0.0)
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
| [fat-tree-web-search.yaml](examples/scenarios/fat-tree-web-search.yaml) | all of it in one file: the web search workload over a fat tree with ECMP and DCTCP, a probe with INT, and samples of the queues |

| Sweep | What it shows |
|---|---|
| [dctcp-cubic.yaml](examples/sweeps/dctcp-cubic.yaml) | the web search workload with DCTCP and with Cubic, at two loads and with two runs of the random numbers each: 8 runs, 4 at a time, and the slowdown and lost packets of each in `sweep.csv` |

## Install

p4sim-tools is an ns-3 module, like P4sim. Release [0.1.0](https://github.com/RoboNets-Dresden/p4sim-tools/releases/tag/v0.1.0) is the first, tested with P4sim 3.0.0; `main` holds the changes after it. The scenario format is at `version: 0`, and may still change.

### In a Docker image of P4sim

P4sim's [Dockerfile](https://github.com/RoboNets-Dresden/p4sim/blob/main/doc/docker.md) builds ns-3 with P4sim, BMv2 and p4c. [test/ci.sh](test/ci.sh) adds p4sim-tools to the ns-3 of the image, builds it and runs its tests and examples, as CI does:

```
git clone https://github.com/RoboNets-Dresden/p4sim.git
docker build -t p4sim p4sim                    # 6 to 30 minutes
git clone https://github.com/RoboNets-Dresden/p4sim-tools.git
docker run -it --name p4sim-tools -v "$PWD/p4sim-tools:/src:ro" p4sim bash
bash /src/test/ci.sh                           # in the container; then cd /ns3
```

### In your ns-3

Clone p4sim-tools next to P4sim and enable it:

```
cd ns-3
git clone https://github.com/RoboNets-Dresden/p4sim-tools.git contrib/p4sim-tools
./ns3 configure --enable-examples --enable-tests      # or with --enable-modules="p4sim;p4sim-tools"
./ns3 build p4sim-scenario
pip install pyyaml jsonschema                         # for YAML files
```

### Requirements

- P4sim on ns-3.39 to ns-3.49, and JsonCpp, which P4sim needs too.
- `output.queues` and `output.queue_depth` need P4sim 3.0.0 or later, the first release with the queue traces of the switches; the runner tells when the P4sim is older.
- `parallel.threads` needs an ns-3 of Unison configured with `--enable-mtp`.
- Python 3 with PyYAML for YAML files, and jsonschema to check them against the schema.

## Not supported

- IPv4 only: the routes, the workloads and the headers of the streams have no IPv6. The streams have no MPLS, GRE or Geneve headers of their own; `custom` headers can write them.
- `routing` fills the tables of the reference router [`p4/ipv4-router`](p4/ipv4-router/ipv4-router.p4) and its INT variant only; switches with other programs need their flow tables.
- Nothing changes during a run: no links that fail, and no programs or flow tables that change at a time.
- Several processes with MPI: P4sim has them, the runner does not; it runs with threads instead.
- `queues.csv` says where a packet was dropped, not why.
- No plots and no graphical interface: the results are CSV files for the tools you use.

## Tests

```
./test.py -s p4sim-tools                                  # the runner, in ns-3
contrib/p4sim-tools/test/run-tests.sh                     # the runner, the examples and sweeps with their checks
python3 -m unittest discover -s contrib/p4sim-tools/python/tests   # the Python tool
```

With Unison's `--enable-mtp`, `run-tests.sh` also runs each example with 2 threads and compares the results with those of the run without threads.

CI ([.github/workflows/ns3.yml](.github/workflows/ns3.yml)) builds P4sim's Docker image with ns-3.39, ns-3.49 and Unison 3.39, at the P4sim in `P4SIM_REF` (release 3.0.0), and runs [test/ci.sh](test/ci.sh) in it: the build of p4sim-tools without warnings, then `run-tests.sh`. The same runs on your machine in an image of P4sim's Dockerfile:

```
docker run --rm -v "$PWD:/src:ro" <image of P4sim> bash /src/test/ci.sh
```

## Layout

| Folder | Contents |
|---|---|
| `model/` | `P4Scenario`: reads, builds and runs a scenario; `P4TrafficSender` and `P4TrafficReceiver`: the streams; `P4FlowSender`, `P4FlowReceiver` and `P4FlowSizeCdf`: the flows of the workloads; `P4SwitchSampler`: the samples; `P4IntCollector`: the collector of INT reports |
| `runner/` | the ns-3 program `p4sim-scenario` |
| `python/` | `p4sim_scenario.py`: checks, converts and runs YAML scenarios, and sweeps of them |
| `schema/` | the JSON Schema of the scenario format |
| `p4/` | `ipv4-router`, the P4 program of `routing`, and `ipv4-router-int`, the same with INT, with their BMv2 JSON (`p4c-bm2-ss --arch v1model`) |
| `examples/scenarios/`, `examples/sweeps/` | example scenarios and sweeps |
| `cdf/` | the distributions of flow sizes for `workloads`, from [datacenter/empirical-traffic-gen](https://github.com/datacenter/empirical-traffic-gen) (Apache-2.0) |
| `doc/` | the [tutorial](doc/tutorial.md), the [scenario format](doc/scenario.md) and [sweeps](doc/sweep.md) |
| `test/` | the tests of the module; `run-tests.sh`: the tests and the examples; `ci.sh`: the tests in P4sim's Docker image |

## License

Apache License 2.0, as P4sim. See [LICENSE](LICENSE).
