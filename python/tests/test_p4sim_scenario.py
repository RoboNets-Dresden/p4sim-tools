# Copyright (c) 2026 TU Dresden
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
"""Tests of python/p4sim_scenario.py: python3 -m unittest discover -s python/tests"""

import json
import re
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import p4sim_scenario as tool  # noqa: E402

ROOT = Path(__file__).resolve().parents[2]
EXAMPLES = ROOT / "examples" / "scenarios"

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

class FindNs3Test(TempFiles):
    def test_given_folder(self):
        self.write("ns3", "")
        self.assertEqual(tool.find_ns3(self.tmp.name), Path(self.tmp.name).resolve())

    def test_no_ns3(self):
        with self.assertRaisesRegex(tool.ScenarioError, "cannot find ns-3"):
            tool.find_ns3(self.tmp.name)


if __name__ == "__main__":
    unittest.main()
