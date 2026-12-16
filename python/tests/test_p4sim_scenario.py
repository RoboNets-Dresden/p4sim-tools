# Copyright (c) 2026 TU Dresden
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
"""Tests of python/p4sim_scenario.py: python3 -m unittest discover -s python/tests"""

import contextlib
import csv
import io
import json
import os
import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import p4sim_scenario as tool  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
EXAMPLES = ROOT / "examples" / "scenarios"
SWEEPS = ROOT / "examples" / "sweeps"

try:
    import yaml  # noqa: F401

    HAVE_YAML = True
except ImportError:
    HAVE_YAML = False

try:
    import jsonschema  # noqa: F401

    HAVE_JSONSCHEMA = True
except ImportError:
    HAVE_JSONSCHEMA = False

HELLO = """
version: 0
name: t
stop: 1s
switches: [{name: s1, program: p.json}]
hosts: [h1, h2]
links: [{from: h1, to: s1}, {from: h2, to: s1}]
"""


class TempFiles(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def write(self, name, text):
        path = Path(self.tmp.name) / name
        path.write_text(text, encoding="utf-8")
        return path


@unittest.skipUnless(HAVE_YAML, "needs PyYAML")
class YamlTest(TempFiles):
    def load(self, text):
        return tool.load(self.write("s.yaml", text))

    def test_mac_addresses_stay_strings(self):
        # YAML 1.1 reads 12:34:56 as the number 45296 (base 60)
        loaded = self.load("a: 12:34:56:78:9a:bc\nb: 10:00:00:00:00:01\nc: 00:00:00:00:00:0a\n")
        self.assertEqual(loaded, {"a": "12:34:56:78:9a:bc", "b": "10:00:00:00:00:01",
                                  "c": "00:00:00:00:00:0a"})

    def test_yaml_12_scalars(self):
        loaded = self.load("a: yes\nb: off\nc: 010\nd: true\ne: 1.5\nf: 10.0.0.1/24\n"
                           "g: 100us\nh: 2026-12-15\ni: 0x10\nj: null\n")
        self.assertEqual(loaded, {"a": "yes", "b": "off", "c": 10, "d": True, "e": 1.5,
                                  "f": "10.0.0.1/24", "g": "100us", "h": "2026-12-15",
                                  "i": 16, "j": None})

    def test_a_key_twice(self):
        with self.assertRaisesRegex(tool.ScenarioError, "'stop' is in this mapping twice"):
            self.load("stop: 1s\nstop: 2s\n")

    def test_convert_keeps_the_scenario(self):
        path = self.write("s.yaml", HELLO)
        out = Path(self.tmp.name) / "s.json"
        self.assertEqual(tool.main(["convert", str(path), "-o", str(out)]), 0)
        self.assertEqual(json.loads(out.read_text()), tool.load(path))
        self.assertEqual(tool.load(out), tool.load(path))


class JsonTest(TempFiles):
    def test_a_key_twice(self):
        path = self.write("s.json", '{"stop": "1s", "stop": "2s"}')
        with self.assertRaisesRegex(tool.ScenarioError, "not valid JSON: the key 'stop'"):
            tool.load(path)


@unittest.skipUnless(HAVE_YAML and HAVE_JSONSCHEMA, "needs PyYAML and jsonschema")
class SchemaTest(TempFiles):
    def check(self, text):
        return tool.check(tool.load(self.write("s.yaml", text)), "s.yaml")

    def test_the_examples_are_valid(self):
        examples = sorted(EXAMPLES.glob("*.yaml"))
        self.assertGreaterEqual(len(examples), 3)
        for path in examples:
            with self.subTest(example=path.name):
                self.assertTrue(tool.check(tool.load(path), path))

    def test_a_minimal_scenario(self):
        self.assertTrue(self.check(HELLO))

    def test_mistakes(self):
        cases = [
            (HELLO + "swithces: []\n", r"'swithces' was unexpected"),
            (HELLO.replace("stop: 1s", "stop: 1"), r"^s.yaml: stop: 1 is not of type 'string'"),
            (HELLO.replace("stop: 1s", "stop: 1 s"), r"^s.yaml: stop: '1 s' does not match"),
            (HELLO.replace("version: 0", "version: 1"), r"^s.yaml: version: 0 was expected"),
            (HELLO.replace("{from: h2, to: s1}", "{from: h2, to: s1, rate: fast}"),
             r"^s.yaml: links\[1\].rate: 'fast' does not match"),
            (HELLO + "applications: [{type: udp-echo-client, host: h1, port: 9}]\n",
             r"^s.yaml: applications\[0\]: 'to' is a required property"),
            (HELLO + "applications: [{type: udp-server, host: h1, port: 9, to: h2}]\n",
             r"^s.yaml: applications\[0\]: 'to' is not one of"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    self.check(text)

    def test_topologies(self):
        for topology in ["{type: line, switches: 3, hosts_per_switch: 2}",
                         "{type: star, hosts: 4}",
                         "{type: leaf-spine, spines: 2, leaves: 4, hosts_per_leaf: 2}",
                         "{type: fat-tree, k: 4, switch_links: {rate: 40Gbps}}"]:
            with self.subTest(topology=topology):
                self.assertTrue(self.check(f"version: 0\nstop: 1s\ntopology: {topology}\n"))
        routed = HELLO.replace("program: p.json", "arch: v1model") + "routing: single-path\n"
        self.assertTrue(self.check(routed))

    def test_topology_mistakes(self):
        top = "version: 0\nstop: 1s\n"
        cases = [
            (top, r"is not valid under any of the given schemas"),
            (HELLO + "topology: {type: star, hosts: 2}\n", r"is not valid under any of"),
            (top + "topology: {type: ring}\n", r"topology.type: 'ring' is not one of"),
            (top + "topology: {type: fat-tree, k: 5}\n", r"topology.k: 5 is not a multiple of 2"),
            (top + "topology: {type: leaf-spine, spines: 2, leaves: 2}\n",
             r"'hosts_per_leaf' is a required property"),
            (top + "topology: {type: star, hosts: 2, k: 4}\n", r"'k' is not one of"),
            (HELLO + "routing: ecmp\n", r"switches\[0\]: .* should not be valid"),
            (HELLO + "routing: ospf\n", r"routing: 'ospf' is not one of"),
            (top + "static_arp: false\ntopology: {type: star, hosts: 2}\n",
             r"static_arp: True was expected"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    self.check(text)


    def test_streams(self):
        vxlan = ("streams:\n"
                 "  - {from: h1, to: h2, rate: 10Mbps, pattern: poisson, size: 200,\n"
                 "     headers: [ethernet, ipv4, {udp: {src_port: {random: [49152, 65535]}}},\n"
                 "               {vxlan: {vni: 100}},\n"
                 "               {ethernet: {src: \"02:00:00:00:00:01\", dst: \"02:00:00:00:00:02\"}},\n"
                 "               {ipv4: {dst: 192.168.0.2, ttl: {list: [8, 16]}}},\n"
                 "               {udp: {dst_port: 7}}]}\n"
                 "  - {from: h1, interval: 1ms, packets: 5,\n"
                 "     headers: [{ethernet: {dst: \"00:00:00:00:00:02\", type: 0x88b5}},\n"
                 "               {custom: {fields: [{name: a, bits: 4, value: 0xf},\n"
                 "                                  {name: b, bits: 4}]}}]}\n")
        self.assertTrue(self.check(HELLO + vxlan))

    def test_stream_mistakes(self):
        def stream(text):
            return HELLO + "streams: [" + text + "]\n"
        cases = [
            (stream("{from: h1, to: h2, headers: [ethernet]}"),
             r"streams\[0\]: .* is not valid under any of the given schemas"),
            (stream("{from: h1, to: h2, rate: 1Mbps, interval: 1ms, headers: [ethernet]}"),
             r"streams\[0\]: .* is valid under each of"),
            (stream("{from: h1, to: h2, interval: 1ms, headers: [ipv4]}"),
             r"streams\[0\].headers\[0\]: 'ipv4' is not valid under any of"),
            (stream("{from: h1, to: h2, interval: 1ms, headers: [ethernet, vlan]}"),
             r"streams\[0\].headers\[1\]: 'vlan' is not valid under any of"),
            (stream("{from: h1, to: h2, interval: 1ms, headers: [ethernet, {ipv4: {tll: 8}}]}"),
             r"streams\[0\].headers\[1\].ipv4: .*\('tll' was unexpected\)"),
            (stream("{from: h1, to: h2, interval: 1ms, size: 2000, headers: [ethernet]}"),
             r"streams\[0\].size: 2000 is greater than the maximum of 1514"),
            (stream("{from: h1, to: h2, interval: 1ms, pattern: burst, headers: [ethernet]}"),
             r"streams\[0\].pattern: 'burst' is not one of"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    self.check(text)


    def test_expect(self):
        expect = ("expect:\n"
                  "  - {in: apps, where: {type: udp-echo-client}, rx_packets: 3}\n"
                  "  - {in: flows, lost_packets: 0, delay_mean_ns: {max: 30000}}\n"
                  "  - {in: streams, where: {name: a, from: h1}, rows: 1}\n"
                  "  - {in: queues, where: {switch: s1, event: drop, port: 1},\n"
                  "     rows: {min: 1, max: 10}}\n"
                  "  - {in: flows, where: {delay_mean_ns: {min: 100}},\n"
                  "     delay_max_ns: {p99: 5000, p99.9: {max: 6000}, sum: {min: 1}}}\n")
        self.assertTrue(self.check(HELLO + expect))

    def test_workloads(self):
        star = "version: 0\nstop: 100ms\ntopology: {type: star, hosts: 4}\n"
        workloads = ("tcp: {congestion: dctcp, segment_size: 1448, min_rto: 5ms,\n"
                     "      delayed_ack: false}\n"
                     "ecn: {threshold: 20}\n"
                     "workloads:\n"
                     "  - {name: web, cdf: web-search, load: 0.5, hosts: [h1, h2, h3]}\n"
                     "  - {size: 100000, load: 0.2, pattern: incast, to: h4, flows: 30,\n"
                     "     port: 8000, start: 10ms, stop: 50ms}\n"
                     "  - {cdf: ./sizes.txt, load: 0.1, pattern: permutation}\n"
                     "expect:\n"
                     "  - {in: fct, where: {workload: web, size_bytes: {max: 100000}},\n"
                     "     slowdown: {p99: {max: 10}, median: {max: 2}, min: 1}}\n"
                     "  - {in: fct, end_ns: {mean: {max: 1e9}}, rx_bytes: {sum: {min: 1}}}\n")
        self.assertTrue(self.check(star + workloads))
        self.assertTrue(self.check(star + "tcp: {delayed_ack: 1ms, ecn: true}\n"))

    def test_workload_mistakes(self):
        star = "version: 0\nstop: 100ms\ntopology: {type: star, hosts: 4}\n"
        def workload(text):
            return star + "workloads: [" + text + "]\n"
        cases = [
            (workload("{load: 0.5}"), r"workloads\[0\]: .* is not valid under any of"),
            (workload("{size: 1000, cdf: web-search, load: 0.5}"),
             r"workloads\[0\]: .* is valid under each of"),
            (workload("{size: 1000}"), r"workloads\[0\]: 'load' is a required property"),
            (workload("{size: 1000, load: 0}"),
             r"workloads\[0\].load: 0 is less than or equal to the minimum of 0"),
            (workload("{size: 1000, load: 2}"),
             r"workloads\[0\].load: 2 is greater than the maximum of 1"),
            (workload("{size: 1000, load: 0.5, pattern: incast}"),
             r"workloads\[0\]: 'to' is a required property"),
            (workload("{size: 1000, load: 0.5, to: h1}"), r"workloads\[0\]: .* should not be valid"),
            (workload("{size: 1000, load: 0.5, pattern: all}"),
             r"workloads\[0\].pattern: 'all' is not one of"),
            (workload("{size: 1000, load: 0.5, hosts: [h1]}"),
             r"workloads\[0\].hosts: \['h1'\] (is too short|should have at least 2 items)"),
            (star + "tcp: {congestion: vegas}\n", r"tcp.congestion: 'vegas' is not one of"),
            (star + "tcp: {delayed_ack: true}\n", r"tcp.delayed_ack: True is not valid under any of"),
            (star + "tcp: {segment_size: 9000}\n",
             r"tcp.segment_size: 9000 is greater than the maximum of 1448"),
            (star + "ecn: {threshold: 0}\n", r"ecn.threshold: 0 is less than the minimum of 1"),
            (HELLO + "ecn: {threshold: 20}\n", r"^s.yaml: 'routing' is a required property"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    self.check(text)

    def test_samples(self):
        star = "version: 0\nstop: 100ms\ntopology: {type: star, hosts: 3}\n"
        samples = ("output:\n"
                   "  queue_depth: {every: 100us}\n"
                   "  counters: {every: 1ms, switches: [s1],\n"
                   "             names: [port_tx, {name: RouterEgress.port_tx, index: 2},\n"
                   "                     {name: port_tx, index: {max: 2}}]}\n"
                   "  registers: {every: 10ms, names: [MyEgress.packets]}\n"
                   "expect:\n"
                   "  - {in: queue_depth, where: {port: 2}, max_packets: {p99: {max: 64}}}\n"
                   "  - {in: counters, where: {index: 2}, bytes: {max: 1e9}}\n"
                   "  - {in: registers, rows: {min: 1}}\n")
        self.assertTrue(self.check(star + samples))

    def test_int(self):
        leaf_spine = ("version: 0\nstop: 100ms\n"
                      "topology: {type: leaf-spine, spines: 2, leaves: 2, hosts_per_leaf: 2}\n")
        telemetry = ("int:\n"
                     "  collector: h4\n"
                     "  max_hops: 4\n"
                     "  flows: [{from: h1, to: h3, port: 5000}, {from: h2, to: h3, port: 5000}]\n"
                     "expect:\n"
                     "  - {in: int, where: {switch: spine2, hop: 1}, queue_packets: {p99: {min: 1}}}\n")
        self.assertTrue(self.check(leaf_spine + telemetry))

    def test_int_mistakes(self):
        leaf_spine = ("version: 0\nstop: 100ms\n"
                      "topology: {type: leaf-spine, spines: 2, leaves: 2, hosts_per_leaf: 2}\n")
        flows = "flows: [{from: h1, to: h3, port: 5000}]"
        cases = [
            (leaf_spine + "int: {" + flows + "}\n", r"int: 'collector' is a required property"),
            (leaf_spine + "int: {collector: h4, flows: []}\n",
             r"int.flows: \[\] (is too short|should be non-empty)"),
            (leaf_spine + "int: {collector: h4, max_hops: 9, " + flows + "}\n",
             r"int.max_hops: 9 is greater than the maximum of 8"),
            (leaf_spine + "int: {collector: h4, flows: [{from: h1, to: h3}]}\n",
             r"int.flows\[0\]: 'port' is a required property"),
            (HELLO + "int: {collector: h2, " + flows + "}\n",
             r"^s.yaml: 'routing' is a required property"),
            (leaf_spine + "expect: [{in: int, event: drop}]\n", r"expect\[0\]: 'event' is not one of"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    self.check(text)

    def test_sample_mistakes(self):
        star = "version: 0\nstop: 100ms\ntopology: {type: star, hosts: 3}\n"
        cases = [
            (star + "output: {queue_depth: 100us}\n",
             r"output.queue_depth: '100us' is not of type 'object'"),
            (star + "output: {queue_depth: {}}\n",
             r"output.queue_depth: 'every' is a required property"),
            (star + "output: {queue_depth: {every: 1ms, switches: []}}\n",
             r"output.queue_depth.switches: \[\] (is too short|should be non-empty)"),
            (star + "output: {counters: {every: 1ms}}\n",
             r"output.counters: 'names' is a required property"),
            (star + "output: {counters: {every: 1ms, names: [{index: 2}]}}\n",
             r"output.counters.names\[0\]: 'name' is a required property"),
            (star + "output: {registers: {every: 1ms, names: [{name: x, index: -1}]}}\n",
             r"output.registers.names\[0\].index: -1 is less than the minimum of 0"),
            (star + "expect: [{in: queue_depth, packets: 1, event: drop}]\n",
             r"expect\[0\]: 'event' is not one of"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    self.check(text)

    def test_expect_mistakes(self):
        def expect(text):
            return HELLO + "expect: [" + text + "]\n"
        cases = [
            (expect("{lost: 0}"), r"expect\[0\]: 'in' is a required property"),
            (expect("{in: logs, rows: 1}"), r"expect\[0\].in: 'logs' is not one of"),
            (expect("{in: flows, lost: 0}"), r"expect\[0\]: 'lost' is not one of"),
            (expect("{in: flows, where: {name: a}, rows: 1}"),
             r"expect\[0\].where: 'name' is not one of"),
            (expect("{in: flows}"), r"expect\[0\]: .* is not valid under any of"),
            (expect("{in: flows, where: {src_host: h1}}"),
             r"expect\[0\]: .* is not valid under any of"),
            (expect("{in: flows, lost_packets: {least: 1}}"),
             r"expect\[0\].lost_packets: 'least' does not match any of the regexes"),
            (expect("{in: flows, rows: -1}"), r"expect\[0\].rows: -1 is less than the minimum of 0"),
            (expect("{in: flows, lost_packets: {p100x: 1}}"),
             r"expect\[0\].lost_packets: 'p100x' does not match any of the regexes"),
            (expect("{in: flows, lost_packets: {mean: {least: 1}}}"),
             r"expect\[0\].lost_packets.mean: .*\('least' was unexpected\)"),
            (expect("{in: fct, where: {name: a}, rows: 1}"), r"expect\[0\].where: 'name' is not one of"),
            (expect("{in: flows, where: {src_host: {least: 1}}, rows: 1}"),
             r"expect\[0\].where.src_host: .*\('least' was unexpected\)"),
        ]
        for text, message in cases:
            with self.subTest(message=message):
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    self.check(text)


class ColumnsTest(unittest.TestCase):
    """The columns that the schema allows in expect are those that the runner writes"""

    def test_schema_and_runner_agree(self):
        source = (ROOT / "model" / "p4-scenario.cc").read_text(encoding="utf-8")
        block = re.search(r"RESULT_COLUMNS\{(.*?)\n\};", source, re.S).group(1)
        runner = {}
        for name, literals in re.findall(r'\{"(\w+)",\s*((?:"[^"]*"\s*)+)\}', block):
            runner[name] = "".join(re.findall(r'"([^"]*)"', literals)).split(",")
        self.assertEqual(sorted(runner), ["apps", "counters", "fct", "flows", "int", "queue_depth",
                                          "queues", "registers", "streams"])
        expect = json.loads(tool.SCHEMA.read_text(encoding="utf-8"))["$defs"]["expect"]
        self.assertEqual(sorted(expect["properties"]["in"]["enum"]), sorted(runner))
        for rule in expect["allOf"]:
            name = rule["if"]["properties"]["in"]["const"]
            with self.subTest(file=name):
                then = rule["then"]
                self.assertEqual(then["properties"]["where"]["propertyNames"]["enum"],
                                 runner[name])
                self.assertEqual(then["propertyNames"]["enum"], ["in", "where", "rows"] + runner[name])

# A scenario for the sweeps, in JSON, which needs no PyYAML
SWEPT = {
    "version": 0, "name": "t", "stop": "1s",
    "switches": [{"name": "s1", "program": "p.json"}], "hosts": ["h1", "h2"],
    "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"}],
    "applications": [{"type": "udp-echo-server", "host": "h2", "port": 9},
                     {"type": "udp-echo-client", "host": "h1", "to": "h2", "port": 9}],
}


class SweepTest(TempFiles):
    def sweep(self, sweep, scenario=None):
        self.write("s.json", json.dumps(SWEPT if scenario is None else scenario))
        return tool.load_sweep(self.write("w.json", json.dumps({"scenario": "s.json", **sweep})))

    @unittest.skipUnless(HAVE_YAML, "needs PyYAML")
    def test_the_examples_are_valid(self):
        files = sorted(SWEEPS.glob("*.yaml"))
        self.assertTrue(files)
        for path in files:
            with self.subTest(file=path.name):
                sweep = tool.load_sweep(path)
                runs = list(tool.sweep_runs(sweep))
                self.assertGreater(len(runs), 1)
                for number, _, scenario in runs:
                    tool.check(scenario, f"{path.name} run {number}")

    def test_places(self):
        self.assertEqual(tool._place("stop"), ["stop"])
        self.assertEqual(tool._place("workloads[0].load"), ["workloads", 0, "load"])
        self.assertEqual(tool._place("a.b[1][2].c-d"), ["a", "b", 1, 2, "c-d"])
        for text in ["", "a..b", "0a", "a[x]", "a[0]b", ".a", "a.", "a[-1]", 3]:
            with self.subTest(text=text):
                self.assertIsNone(tool._place(text))

    def test_runs(self):
        sweep = self.sweep({
            "set": {"tcp": {"min_rto": "5ms"}, "applications[1].packets": 3},
            "vary": {"stop": ["1s", "2s"], "tcp.congestion": ["dctcp", "cubic", "newreno"]},
        })
        runs = list(tool.sweep_runs(sweep))
        self.assertEqual([number for number, _, _ in runs], list(range(6)))
        # The last place changes fastest
        self.assertEqual([values for _, values, _ in runs][:4], [
            ("1s", "dctcp"), ("1s", "cubic"), ("1s", "newreno"), ("2s", "dctcp")])
        _, _, scenario = runs[4]
        self.assertEqual(scenario["stop"], "2s")
        self.assertEqual(scenario["tcp"], {"min_rto": "5ms", "congestion": "cubic"})
        self.assertEqual(scenario["applications"][1]["packets"], 3)
        # Each run has a scenario of its own
        runs[0][2]["tcp"]["min_rto"] = "1ms"
        self.assertEqual(runs[1][2]["tcp"]["min_rto"], "5ms")
        self.assertNotIn("tcp", sweep["scenario"])
        self.assertEqual(sweep["jobs"], 1)
        self.assertEqual(sweep["out"], "p4sim-results/w")

    def test_mistakes(self):
        vary = {"vary": {"stop": ["1s"]}}
        for sweep, message in [
            ({"scenario": None, **vary}, "give scenario"),
            ({"scenario": "s.json"}, "give vary"),
            ({"scenario": "s.json", **vary, "sweep": 1}, "sweep: not a key of a sweep"),
            ({"scenario": "x.json", **vary}, "x.json: cannot read it"),
            ({"scenario": 1, **vary}, "scenario: expected the path of a scenario file"),
            ({"vary": {}}, "vary: expected a mapping of places"),
            ({"vary": {"stop": "1s"}}, r"vary: stop: expected a list of one or more values, "
                                       r"got \"1s\""),
            ({"vary": {"stop": []}}, "vary: stop: expected a list of one or more values"),
            ({"vary": {"a..b": [1]}}, "vary: a..b: not a place in the scenario"),
            ({"vary": {"tcp": [{}], "tcp.congestion": ["cubic"]}},
             "vary: tcp.congestion is inside tcp"),
            ({"set": {"tcp.min_rto": "5ms"}, "vary": {"tcp": [{}]}},
             "vary: tcp would replace set: tcp.min_rto"),
            ({"vary": {"applications[2].port": [9]}},
             r"vary: applications\[2\].port: applications has 2 items, no \[2\]"),
            ({"vary": {"workloads[0].load": [0.5]}},
             r"vary: workloads\[0\].load: the scenario has no workloads"),
            ({"vary": {"stop.time": [1]}}, "vary: stop.time: stop is \"1s\", not a mapping"),
            ({"vary": {"hosts.h1": [1]}}, "vary: hosts.h1: hosts is a list, not a mapping"),
            ({"vary": {"name[0]": [1]}}, r"vary: name\[0\]: name is \"t\", not a list"),
            ({**vary, "summary": []}, "summary: expected a mapping of names"),
            ({**vary, "summary": {"x": "fct"}}, "summary.x: expected a mapping such as"),
            ({**vary, "summary": {"x": {"slowdown": "p99"}}}, "summary.x: give in, the results"),
            ({**vary, "summary": {"x": {"in": "fcts"}}}, "summary.x.in: expected one of apps"),
            ({**vary, "summary": {"x": {"in": "fct", "slowdwn": "p99"}}},
             r"summary.x.slowdwn: fct.csv has no column slowdwn \(its columns: flow, "),
            ({**vary, "summary": {"x": {"in": "fct", "where": {"size": 1}}}},
             "summary.x.where.size: fct.csv has no column size"),
            ({**vary, "summary": {"x": {"in": "fct", "where": {}}}},
             "summary.x.where: expected a mapping of columns"),
            ({**vary, "summary": {"x": {"in": "fct", "where": {"flow": True}}}},
             "summary.x.where.flow: expected a number, a text or {min, max}, got true"),
            ({**vary, "summary": {"x": {"in": "fct", "where": {"flow": {"least": 1}}}}},
             "summary.x.where.flow: expected a range"),
            ({**vary, "summary": {"x": {"in": "fct", "slowdown": "p99", "fct_ns": "max"}}},
             "summary.x: give one column and its statistic"),
            ({**vary, "summary": {"x": {"in": "fct", "slowdown": "p100"}}},
             r"summary.x.slowdown: give min, max, mean, median, sum or a percentile such as "
             r"p99 \(above 0 and below 100\), got \"p100\""),
            ({**vary, "summary": {"x": {"in": "fct", "slowdown": {"p99": 1}}}},
             "summary.x.slowdown: give min, max"),
            ({**vary, "summary": {"stop": {"in": "fct"}}}, "summary: stop: sweep.csv has a column"),
            ({**vary, "summary": {"status": {"in": "fct"}}}, "summary: status: sweep.csv has a"),
            ({**vary, "summary": {"a b": {"in": "fct"}}}, "summary: a b: a name has a letter"),
            ({**vary, "jobs": 0}, "jobs: expected the number of runs at the same time"),
            ({**vary, "jobs": True}, "jobs: expected the number"),
            ({**vary, "out": ""}, "out: expected the folder of the results"),
        ]:
            with self.subTest(message=message):
                # The scenario s.json, unless the case gives another or none (None)
                sweep = {"scenario": "s.json", **sweep}
                if sweep["scenario"] is None:
                    del sweep["scenario"]
                self.write("s.json", json.dumps(SWEPT))
                path = self.write("w.json", json.dumps(sweep))
                with self.assertRaisesRegex(tool.ScenarioError, message):
                    tool.load_sweep(path)

    def test_summary(self):
        folder = Path(self.tmp.name)
        self.write("fct.csv", "flow,workload,size_bytes,end_ns,slowdown\n"
                              "0,web,1000,10,1.5\n"
                              "1,web,2000,,\n"
                              "2,web,500000,30,4\n"
                              "3,web,3000,40,2\n"
                              "4,data,8000,50,1\n")
        columns = tool.result_columns()

        def item(**given):
            return tool._summary_item(given, columns, "summary.x")

        summary = {
            "rows": item(**{"in": "fct"}),
            "unfinished": item(**{"in": "fct", "where": {"end_ns": ""}}),
            "web": item(**{"in": "fct", "where": {"workload": "web"}}),
            "short": item(**{"in": "fct", "where": {"size_bytes": {"max": 10000}}}),
            "flow_2": item(**{"in": "fct", "where": {"flow": 2}, "slowdown": "max"}),
            # The numbers of slowdown: 1.5, 4, 2, 1; the empty cell is left out
            "min": item(**{"in": "fct", "slowdown": "min"}),
            "max": item(**{"in": "fct", "slowdown": "max"}),
            "sum": item(**{"in": "fct", "slowdown": "sum"}),
            "mean": item(**{"in": "fct", "slowdown": "mean"}),
            # (4 + 2 + 1) / 3, with six decimals
            "long_mean": item(**{"in": "fct", "where": {"size_bytes": {"min": 3000}},
                                 "slowdown": "mean"}),
            # By nearest rank, as expect: the 2nd of 4 for the median, the 4th for p99
            "median": item(**{"in": "fct", "slowdown": "median"}),
            "p99": item(**{"in": "fct", "slowdown": "p99"}),
            "p25": item(**{"in": "fct", "slowdown": "p25"}),
            "p25.1": item(**{"in": "fct", "slowdown": "p25.1"}),
            "none": item(**{"in": "fct", "where": {"end_ns": ""}, "slowdown": "mean"}),
            "nothing": item(**{"in": "fct", "where": {"workload": "x"}, "slowdown": "sum"}),
            "queues": item(**{"in": "queues"}),
            "dropped": item(**{"in": "queues", "where": {"event": "drop"}}),
        }
        values, missing = tool.summarize(folder, summary)
        self.assertEqual(values, {
            "rows": "5", "unfinished": "1", "web": "4", "short": "4", "flow_2": "4",
            "min": "1", "max": "4", "sum": "8.5", "mean": "2.125", "long_mean": "2.333333",
            "median": "1.5",
            "p99": "4", "p25": "1", "p25.1": "1.5", "none": "", "nothing": "",
            "queues": "", "dropped": "",
        })
        self.assertEqual(missing, ["queues.csv"])

    def test_values_as_cells(self):
        for value, text in [(0.3, "0.3"), (2.0, "2"), (5, "5"), (True, "true"), (None, ""),
                            ("cubic", "cubic"), ({"a": [1, 2]}, '{"a":[1,2]}'), (1e-7, "1e-07")]:
            with self.subTest(value=value):
                self.assertEqual(tool._text(value), text)

    def test_dry_run(self):
        self.write("s.json", json.dumps(SWEPT))
        path = self.write("w.json", json.dumps({
            "scenario": "s.json", "vary": {"stop": ["1s", "2s"], "seed": [1, 2]}, "jobs": 2}))
        shown = io.StringIO()
        with contextlib.redirect_stdout(shown):
            self.assertEqual(tool.run_sweep(path, dry_run=True), 0)
        lines = shown.getvalue().splitlines()
        self.assertRegex(lines[0], r"^sweep w: 4 runs of .*s\.json, 2 at a time, results in "
                                   r"p4sim-results.w$")
        self.assertEqual(lines[1:], ["  runs/000  stop=1s seed=1", "  runs/001  stop=1s seed=2",
                                     "  runs/002  stop=2s seed=1", "  runs/003  stop=2s seed=2"])


# An ns3 for the tests of the sweeps: it writes fct.csv from the scenario, and
# exits as the runner would: with 3 for stop 2s and seed 2, with 1 for stop 3s
FAKE_NS3 = r"""#!/usr/bin/env python3
import json, shlex, sys
from pathlib import Path
if sys.argv[1] == "build":
    sys.exit(0)
args = dict(arg.split("=", 1) for arg in shlex.split(sys.argv[-1])[1:])
scenario = json.loads(Path(args["--file"]).read_text())
out = Path(args["--out"])
stop, seed = scenario["stop"], scenario["seed"]
if stop == "3s":
    print("p4sim-scenario: " + args["--file"] + ": stop: too late")
    print("Command 'p4sim-scenario' returned non-zero exit status 1.")
    sys.exit(1)
(out / "fct.csv").write_text("flow,slowdown\n0,%d\n1,%d\n2,\n" % (seed, 10 * seed))
print("results in", out)
sys.exit(3 if (stop, seed) == ("2s", 2) else 0)
"""


@unittest.skipIf(os.name == "nt", "runs a script as ns3")
class SweepRunTest(TempFiles):
    def test_a_sweep(self):
        ns3 = Path(self.tmp.name) / "ns-3"
        ns3.mkdir()
        (ns3 / "ns3").write_text(FAKE_NS3, encoding="utf-8")
        (ns3 / "ns3").chmod(0o755)
        self.write("s.json", json.dumps(SWEPT))
        path = self.write("w.json", json.dumps({
            "scenario": "s.json",
            "vary": {"stop": ["1s", "2s", "3s"], "seed": [1, 2]},
            "summary": {"flows": {"in": "fct"}, "p99": {"in": "fct", "slowdown": "p99"},
                        "lost": {"in": "flows", "lost_packets": "sum"}},
            "jobs": 3,
        }))
        out = Path(self.tmp.name) / "results"
        (out / "runs" / "009").mkdir(parents=True)  # of an earlier sweep
        shown = io.StringIO()
        with contextlib.redirect_stdout(shown):
            status = tool.run_sweep(path, ns3=ns3, out=out)
        self.assertEqual(status, 1, shown.getvalue())
        with (out / "sweep.csv").open(newline="", encoding="utf-8") as table:
            rows = list(csv.reader(table))
        self.assertEqual(rows[0], ["dir", "stop", "seed", "status", "wall_time_s", "flows", "p99",
                                   "lost"])
        self.assertEqual([row[:4] + row[5:] for row in rows[1:]], [
            ["runs/000", "1s", "1", "ok", "3", "10", ""],
            ["runs/001", "1s", "2", "ok", "3", "20", ""],
            ["runs/002", "2s", "1", "ok", "3", "10", ""],
            ["runs/003", "2s", "2", "checks do not hold", "3", "20", ""],
            ["runs/004", "3s", "1", "failed", "", "", ""],
            ["runs/005", "3s", "2", "failed", "", "", ""],
        ])
        self.assertEqual(sorted(p.name for p in (out / "runs").iterdir()),
                         ["000", "001", "002", "003", "004", "005"])
        self.assertTrue((out / "sweep.json").is_file())
        self.assertTrue((out / "scenario.json").is_file())
        self.assertEqual(json.loads((out / "runs" / "003" / "scenario.json").read_text())["stop"],
                         "2s")
        self.assertIn("results in", (out / "runs" / "000" / "run.log").read_text())
        text = shown.getvalue()
        self.assertIn("runs/004  stop=3s seed=1  failed", text)
        self.assertIn("      p4sim-scenario: ", text)
        self.assertNotIn("returned non-zero exit status", text)
        self.assertIn("6 runs: 3 ok, 1 with checks that do not hold, 2 failed", text)
        self.assertIn("flows.csv is missing in 4 of the runs", text)


FAKE_RUNNER = r"""#!/usr/bin/env python3
import json, shlex, sys
from pathlib import Path
args = dict(arg.split("=", 1) for arg in shlex.split(sys.argv[-1])[1:])
scenario = json.loads(Path(args["--file"]).read_text())
if scenario["stop"] == "1s":
    sys.stderr.write("p4sim-scenario: " + args["--file"] + ': links[0].to: no switch or host named "s9"\n')
    print("Command '" + sys.argv[-1] + "' returned non-zero exit status 1.")
    sys.exit(1)
print("scenario t")
sys.stderr.write("a warning\n")
print("results in", args["--out"])
sys.exit(3)
"""


@unittest.skipIf(os.name == "nt", "runs a script as ns3")
class RunTest(TempFiles):
    def setUp(self):
        super().setUp()
        self.ns3 = Path(self.tmp.name) / "ns-3"
        self.ns3.mkdir()
        (self.ns3 / "ns3").write_text(FAKE_RUNNER, encoding="utf-8")
        (self.ns3 / "ns3").chmod(0o755)

    def run_tool(self, scenario):
        path = self.write("bad.json", json.dumps(scenario))
        output, errors = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
            status = tool.run(str(path), ns3=self.ns3, out=Path(self.tmp.name) / "out", build=False)
        return path, status, output.getvalue(), errors.getvalue()

    def test_a_mistake_names_the_scenario_file(self):
        path, status, output, errors = self.run_tool(SWEPT)
        self.assertEqual(status, 1)
        self.assertEqual(errors, f'p4sim-scenario: {path}: links[0].to: no switch or host named "s9"\n')
        self.assertEqual(output, "")

    def test_other_output_and_the_exit_status_pass(self):
        path, status, output, errors = self.run_tool(dict(SWEPT, stop="2s"))
        self.assertEqual(status, 3)
        self.assertEqual(output, f"scenario t\nresults in {Path(self.tmp.name).resolve() / 'out'}\n")
        self.assertEqual(errors, "a warning\n")


class FindNs3Test(TempFiles):
    def test_given_folder(self):
        self.write("ns3", "")
        self.assertEqual(tool.find_ns3(self.tmp.name), Path(self.tmp.name).resolve())

    def test_no_ns3(self):
        with self.assertRaisesRegex(tool.ScenarioError, "cannot find ns-3"):
            tool.find_ns3(self.tmp.name)


if __name__ == "__main__":
    unittest.main()
