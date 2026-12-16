# Tutorial

This tutorial tries each feature of p4sim-tools once: a scenario, its checks, topologies and routing, streams with headers of your own, the queues of the switches, data-center workloads, telemetry, sweeps and threads. Each section gives the commands, then what to look at. [scenario.md](scenario.md) and [sweep.md](sweep.md) describe each key.

## Setup

The tutorial runs in a Docker image of P4sim, so nothing is installed on your machine. Build the image (6 to 30 minutes, [P4sim's doc/docker.md](https://github.com/RoboNets-Dresden/p4sim/blob/main/doc/docker.md)), and start a container with p4sim-tools at `/src`:

```sh
git clone https://github.com/RoboNets-Dresden/p4sim.git
docker build -t p4sim p4sim
git clone https://github.com/RoboNets-Dresden/p4sim-tools.git
docker run -it --name p4sim-tools -v "$PWD/p4sim-tools:/src:ro" p4sim bash
```

In the container, [`test/ci.sh`](../test/ci.sh) copies p4sim-tools into `/ns3/contrib`, builds it, and runs its tests, the examples and the example sweep; its last line counts them, and none should fail. jsonschema lets the tool check files against the schema:

```bash
bash /src/test/ci.sh
apt-get update -qq && apt-get install -y -qq python3-jsonschema
cd /ns3
p4s() { python3 /ns3/contrib/p4sim-tools/python/p4sim_scenario.py "$@"; }
EX=contrib/p4sim-tools/examples
```

`p4s` is short for the tool, and `EX` is the folder of the examples. After `exit`, `docker start -ai p4sim-tools` brings you back into the container: run the last three lines again.

## 1. A scenario

```bash
cat $EX/scenarios/hello.yaml
p4s run --no-build $EX/scenarios/hello.yaml
ls p4sim-results/hello
cut -d, -f2,3,9,11,13,14 p4sim-results/hello/flows.csv
```

- The file has the switch with its P4 program and flow table, the hosts, the links, the applications and the results to write.
- The runner prints what each application sent and received, and where it wrote the results.
- `flows.csv` has the loss and delay of each flow; `h1.pcap` has the frames of h1, for Wireshark.
- `--no-build` leaves out the build of ns-3, which `ci.sh` made; without it, the tool builds first.

## 2. Mistakes

```bash
p4s check $EX/scenarios/*.yaml
p4s convert $EX/scenarios/hello.yaml | head -15
sed '0,/to: s1}/s//to: s9}/' $EX/scenarios/hello.yaml > /tmp/bad.yaml
p4s run --no-build /tmp/bad.yaml; echo "exit $?"
p4s convert /tmp/bad.yaml -o /tmp/bad.json
./ns3 run --no-build "p4sim-scenario --file=/tmp/bad.json --check"; echo "exit $?"
```

- `check` checks files against the JSON Schema; `convert` writes the JSON that the runner reads.
- A mistake comes with its place in the file, `links[0].to: no switch or host named "s9"`, and the exit status 1.
- The runner reads JSON without Python; `--check` checks a file without running it.

## 3. Checks of the results

```bash
sed -n '/^expect:/,$p' $EX/scenarios/hello.yaml
sed 's/rx_packets: 3/rx_packets: 4/' $EX/scenarios/hello.yaml > /tmp/strict.yaml
p4s run --no-build /tmp/strict.yaml; echo "exit $?"
```

- The two checks of hello hold. With 4 replies expected, the runner says which check does not hold, in which rows and with which value, and exits with 3.
- `run-tests.sh` and CI test each example this way.

## 4. Topologies and routing

```bash
sed -n '/^topology:/,/^routing/p' $EX/scenarios/leaf-spine.yaml
p4s run --no-build $EX/scenarios/leaf-spine.yaml
python3 -m json.tool p4sim-results/leaf-spine/network.json | head -30
cat p4sim-results/leaf-spine/tables/leaf1.txt
p4s run --no-build $EX/scenarios/fat-tree.yaml
sed 's/^routing: ecmp/routing: single-path/' $EX/scenarios/leaf-spine.yaml > /tmp/single.yaml
p4s run --no-build --out /tmp/single /tmp/single.yaml; echo "exit $?"
diff p4sim-results/leaf-spine/tables/leaf1.txt /tmp/single/tables/leaf1.txt
grep ',drop,' /tmp/single/queues.csv | cut -d, -f2,4 | sort | uniq -c
```

- With `topology` and `routing`, the runner makes the switches, hosts, links and addresses (`network.json`), and fills the tables of the reference router (`tables/<switch>.txt`, commands of `simple_switch_CLI`).
- With `ecmp`, leaf1 sends to the other leaves through `ecmp_select`, over both spines; with `single-path`, through one spine, chosen by the destination.
- With `single-path`, all traffic to leaf3 (h5 and h6) takes spine1. Two of the three checks of the example do not hold: spine2 gets no packets, and the flows lose packets at port 2 of spine1, towards leaf3, as the last command shows. The runner exits with 3.

## 5. Streams

```bash
sed -n '/^streams:/,/^output/p' $EX/scenarios/custom-headers.yaml
p4s run --no-build $EX/scenarios/custom-headers.yaml
cat p4sim-results/custom-headers/streams.csv
p4s run --no-build $EX/scenarios/vxlan-leaf-spine.yaml
cut -d, -f1-4,9,10 p4sim-results/vxlan-leaf-spine/streams.csv
p4s run --no-build $EX/scenarios/basic-tunnel.yaml
cut -d, -f1-4,9 p4sim-results/basic-tunnel/streams.csv
```

- A stream lists the headers of its frames, headers of your own too; a field is fixed, incrementing, random or taken from a list, and the frames come at a constant rate or as Poisson traffic.
- `streams.csv` has the frames that each stream sent, received, lost and reordered, and their delay.
- In basic-tunnel, a header that the parser reads is forwarded by its fields; the frames of `unknown-type`, whose header the parser does not read, are all lost.

## 6. The queues of the switches

```bash
p4s run --no-build $EX/scenarios/two-switches.yaml
head -5 p4sim-results/two-switches/queues.csv
tail -n +2 p4sim-results/two-switches/queues.csv | cut -d, -f2-4 | sort | uniq -c | sort -rn
```

- `queues.csv` has a row for each packet that enters, leaves or is dropped from an output queue of a switch, with the packets in the queue and the time the packet waited.
- The 10 Mbps link between the switches fills the queue of port 2 of s1, and the drops are there.

## 7. Data-center workloads

```bash
sed -n '/^routing/,$p' $EX/scenarios/dctcp-web-search.yaml
p4s run --no-build $EX/scenarios/dctcp-web-search.yaml
head -5 p4sim-results/dctcp-web-search/fct.csv
sort -t, -k10 -g p4sim-results/dctcp-web-search/fct.csv | tail -3
```

- `workloads` makes TCP flows with the sizes of the web search workload (from the DCTCP paper) that fill half of the links of the hosts.
- `tcp` selects DCTCP, and `ecn` lets the reference router mark packets with CE when its queues grow.
- `fct.csv` has a row for each flow: its start and end, its completion time, the time it would take alone, and their ratio, the slowdown. The last command shows the three slowest flows.
- `expect` checks the median and the 99th percentile of the slowdown.

## 8. Telemetry

```bash
sed -n '/^int:/,$p' $EX/scenarios/int-leaf-spine.yaml
p4s run --no-build $EX/scenarios/int-leaf-spine.yaml
head -7 p4sim-results/int-leaf-spine/int.csv
awk -F, 'NR>1 && $10 != "" {k=$7" port "$9; n[k]++; q[k]+=$12; t[k]+=$10} END {for (k in n) printf "%-14s hops %5d  queue mean %5.1f  latency mean %8.0f ns\n", k, n[k], q[k]/n[k], t[k]/n[k]}' p4sim-results/int-leaf-spine/int.csv | sort
grep '^190000000' p4sim-results/int-leaf-spine/counters.csv
sed 's/^  counters: .*/&\n  queue_depth: {every: 10ms, switches: [spine2]}/' $EX/scenarios/int-leaf-spine.yaml > /tmp/depth.yaml
p4s run --no-build --out /tmp/depth /tmp/depth.yaml
grep ',spine2,1,' /tmp/depth/queue_depth.csv | head -6
```

- Two tenants meet at port 1 of spine2. `int.csv` has each switch of each report of INT, and the `awk` command averages them: at port 1 of spine2, a packet waits about 5 ms behind 58 others on average; at the uplinks of leaf1 and leaf3, it does not wait.
- `counters.csv` has samples of the counter `port_tx` of the reference router, the packets that left each port.
- `queue_depth.csv` has samples of the packets and bytes waiting at each port, and the most since the sample before.
- `output.registers` samples registers as `output.counters` samples counters; the reference router has none.

## 9. Sweeps

```bash
sed -n '/^scenario:/,$p' $EX/sweeps/dctcp-cubic.yaml
p4s sweep --dry-run $EX/sweeps/dctcp-cubic.yaml
p4s sweep --no-build $EX/sweeps/dctcp-cubic.yaml; echo "exit $?"
cat p4sim-results/dctcp-cubic/sweep.csv
ls p4sim-results/dctcp-cubic/runs/006
awk -F, 'NR>1 {k=$2" load "$3; n[k]++; p[k]+=$9; l[k]+=$11} END {for (k in n) printf "%-16s slowdown_p99 mean %6.1f  lost mean %6.1f\n", k, p[k]/n[k], l[k]/n[k]}' p4sim-results/dctcp-cubic/sweep.csv | sort
```

- One file runs the web search workload with DCTCP and with Cubic, at two loads, with two runs of the random numbers each: 8 runs, 4 at a time (`jobs`, or `--jobs`).
- `sweep.csv` has a row for each run: its values, whether it ran and its checks hold, its time on the clock, and the summary. Each run keeps all its results in `runs/<number>/`.
- The two runs of a combination differ only in their random numbers: compare them before the means.
- Ctrl-C stops the runs; `sweep.csv` keeps those that ended.

## 10. A scenario of your own

```bash
cat > /tmp/my.yaml <<'EOF'
version: 0
name: my-first
stop: 200ms
topology:
  type: leaf-spine
  spines: 2
  leaves: 2
  hosts_per_leaf: 2
  host_links: {rate: 10Gbps, delay: 1us}
  switch_links: {rate: 10Gbps, delay: 1us}
routing: ecmp
tcp: {congestion: dctcp, min_rto: 5ms, delayed_ack: false}
ecn: {threshold: 20}
workloads:
  - {name: web, cdf: web-search, load: 0.4, flows: 20, stop: 50ms}
output:
  queue_depth: {every: 10ms}
expect:
  - {in: fct, rows: 20, end_ns: {min: 0}}
EOF
p4s check /tmp/my.yaml
p4s run --no-build /tmp/my.yaml; echo "exit $?"
cut -d, -f1,3,4,5,10 p4sim-results/my-first/fct.csv | head
```

From here, [scenario.md](scenario.md) describes each key and result file, and [sweep.md](sweep.md) the sweeps.

## 11. Threads

Threads need ns-3 of Unison, with its multithreaded simulator: an image of P4sim's Dockerfile with three more arguments (out of the container):

```sh
docker build --build-arg NS3_REPO=https://github.com/NASA-NJU/UNISON-for-ns-3.git \
    --build-arg NS3_VERSION=unison-3.39 --build-arg NS3_MTP=yes -t p4sim:unison p4sim
docker run -it --name p4sim-tools-unison -v "$PWD/p4sim-tools:/src:ro" p4sim:unison bash
```

In this container, `ci.sh` also runs each example with 2 threads and compares the results with those of the run without threads:

```bash
bash /src/test/ci.sh
cd /ns3
p4s() { python3 /ns3/contrib/p4sim-tools/python/p4sim_scenario.py "$@"; }
```

A sweep runs the fat tree with 0, 2 and 4 threads:

```bash
cat > /tmp/threads.yaml <<'EOF'
scenario: /ns3/contrib/p4sim-tools/examples/scenarios/fat-tree.yaml
set:
  expect: []
  output.flows: false
vary:
  parallel.threads: [0, 2, 4]
summary:
  received: {in: apps, rx_packets: sum}
EOF
p4s sweep --no-build /tmp/threads.yaml
cat p4sim-results/threads/sweep.csv
diff p4sim-results/threads/runs/000/apps.csv p4sim-results/threads/runs/002/apps.csv && echo "4 threads: the same apps.csv"
```

- `parallel.threads` runs the same scenario with threads, and its results are those of the run without threads.
- `jobs` is 1, so the runs do not share the cores, and their `wall_time_s` compare. This fat tree is small and runs in less than a second; threads gain more in larger networks with more traffic.

## The end

`exit` leaves the container, which keeps its results; `docker rm -f p4sim-tools p4sim-tools-unison` removes the containers with their results.
