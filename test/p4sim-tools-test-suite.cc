/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#include "ns3/internet-module.h"
#include "ns3/p4-scenario.h"
#include "ns3/p4-switch-net-device.h"
#include "ns3/p4-workload.h"
#include "ns3/packet.h"
#include "ns3/random-variable-stream.h"
#include "ns3/test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <json/json.h>
#include <map>
#include <set>
#include <sstream>

using namespace ns3;

// TestCase::Duration::QUICK from ns-3.42 on
#if P4SIM_TOOLS_NS3_MINOR >= 42
#define P4SIM_TOOLS_QUICK TestCase::Duration::QUICK
#else
#define P4SIM_TOOLS_QUICK TestCase::QUICK
#endif

namespace
{

/// The folder of p4sim-tools, for the flow tables of the examples
const std::string TOOLS_DIR = P4SIM_TOOLS_SOURCE_DIR;

/// The smallest scenario: two hosts on a switch with hello.p4
const std::string MINIMAL = R"({
  "version": 0,
  "name": "t",
  "stop": "1s",
  "switches": [{"name": "s1", "program": "p4sim:examples/p4src/hello/hello.json"}],
  "hosts": ["h1", "h2"],
  "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"}]
})";

/// Three hosts on a switch with routing, for workloads and ecn
const std::string STAR = R"({
  "version": 0,
  "name": "t",
  "stop": "100ms",
  "topology": {"type": "star", "hosts": 3, "host_links": {"rate": "10Gbps", "delay": "1us"}}
})";

/// \return \p text with \p from replaced by \p to; \p from must be in it
std::string
Replace(const std::string& text, const std::string& from, const std::string& to)
{
    size_t at = text.find(from);
    NS_ABORT_MSG_IF(at == std::string::npos, "test: no " << from);
    return text.substr(0, at) + to + text.substr(at + from.size());
}

/// \return the lines of a file, each split at its commas
std::vector<std::vector<std::string>>
ReadCsv(const std::string& path)
{
    std::vector<std::vector<std::string>> rows;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line))
    {
        std::vector<std::string> cells;
        std::stringstream cellsOf(line);
        std::string cell;
        while (std::getline(cellsOf, cell, ','))
        {
            cells.push_back(cell);
        }
        if (!line.empty() && line.back() == ',')
        {
            cells.emplace_back();
        }
        rows.push_back(cells);
    }
    return rows;
}

/// \return the column \p name of the CSV rows, by the header in the first row
size_t
Column(const std::vector<std::vector<std::string>>& rows, const std::string& name)
{
    const auto& header = rows.at(0);
    auto it = std::find(header.begin(), header.end(), name);
    NS_ABORT_MSG_IF(it == header.end(), "test: no column " << name);
    return it - header.begin();
}

/// \return \p bytes as hex digits
std::string
Hex(const std::vector<uint8_t>& bytes)
{
    std::ostringstream hex;
    for (uint8_t byte : bytes)
    {
        hex << std::hex << std::setw(2) << std::setfill('0') << int(byte);
    }
    return hex.str();
}

} // namespace

/**
 * \ingroup p4sim-tools-tests
 * Load() reports each mistake with its place in the scenario
 */
class P4ScenarioMistakesTestCase : public TestCase
{
  public:
    P4ScenarioMistakesTestCase()
        : TestCase("Load() names the place and the kind of each mistake")
    {
    }

  private:
    void Expect(const std::string& json, const std::string& message)
    {
        P4Scenario scenario;
        std::string error;
        try
        {
            scenario.LoadString(json, TOOLS_DIR);
        }
        catch (const P4ScenarioError& e)
        {
            error = e.what();
        }
        NS_TEST_EXPECT_MSG_NE(error.find(message),
                              std::string::npos,
                              "expected \"" << message << "\", got \"" << error << "\"");
    }

    void DoRun() override
    {
        const std::string& m = MINIMAL;
        const std::string link0 = R"({"from": "h1", "to": "s1"})";
        const std::string link1 = R"({"from": "h2", "to": "s1"})";
        const std::string hosts = R"(["h1", "h2"])";
        auto app = [&m](const std::string& json) {
            return Replace(m, R"("hosts")", R"("applications": [)" + json + R"(], "hosts")");
        };

        // The file and the top level
        Expect("{\"version\": 0,", "the scenario is not valid JSON");
        Expect(Replace(m, R"("stop": "1s")", R"("stop": "1s", "stop": "2s")"), "not valid JSON");
        Expect(Replace(m, R"("name": "t")", R"("name": "t", "swithces": [])"),
               "unknown key \"swithces\" (known keys: version, name,");
        Expect(Replace(m, R"("version": 0)", R"("version": 1)"),
               "version: this runner reads version 0");
        Expect(Replace(m, R"("stop": "1s",)", ""), "missing key \"stop\"");
        Expect(Replace(m, R"("stop": "1s")", R"("stop": "1 s")"),
               "stop: expected a time such as \"2s\"");
        Expect(Replace(m, R"("stop": "1s")", R"("stop": 1)"), "stop: expected a time");
        Expect(Replace(m, R"("stop": "1s")", R"("stop": "0s")"), "stop: must be after 0s");
        Expect(Replace(m, R"("name": "t")", R"("name": "1t")"), "name: \"1t\" is not a name");
        Expect(Replace(m, R"("name": "t")", R"("name": "t", "seed": 0)"),
               "seed: must be 1 or more");
        Expect(Replace(m, R"("name": "t")", R"("name": "t", "seed": -1)"),
               "seed: expected a whole number");
        Expect(Replace(m, R"("name": "t")", R"("name": "t", "requires": {"p4sim": "99.0"})"),
               "requires.p4sim: the scenario needs P4sim 99.0");
        Expect(Replace(m, R"("name": "t")", R"("name": "t", "requires": {"p4sim": "two"})"),
               "requires.p4sim: expected a version");

        // Switches
        Expect(Replace(m, "hello/hello.json", "hello/none.json"), "switches[0].program: no file ");
        Expect(Replace(m, R"("name": "s1")", R"("name": "s1", "arch": "tna")"),
               "switches[0].arch: unknown architecture \"tna\" (v1model, psa or pna)");
        Expect(Replace(m, R"("name": "s1")", R"("name": "s1", "attributes": {"Speed": 1})"),
               "switches[0].attributes.Speed: ns3::P4SwitchNetDevice has no attribute \"Speed\"");
        // ns-3 stops the program on these values, so the runner checks them first
        auto attribute = [&m](const std::string& attributes) {
            return Replace(m,
                           R"("name": "s1")",
                           R"("name": "s1", "attributes": {)" + attributes + "}");
        };
        Expect(attribute(R"("QueueBufferSize": "many")"),
               "switches[0].attributes.QueueBufferSize: expected a whole number such as 128, "
               "got \"many\"");
        Expect(attribute(R"("QueueBufferSize": -1)"), "expected a whole number such as 128");
        Expect(attribute(R"("QueueScheduler": "ns3::NoSuchScheduler")"),
               "switches[0].attributes.QueueScheduler: expected a type of ns-3 and its "
               "attributes");
        Expect(attribute(R"("QueueScheduler": "ns3::P4StrictPriorityScheduler[Foo=1]")"),
               "switches[0].attributes.QueueScheduler: ns3::P4StrictPriorityScheduler has no "
               "attribute \"Foo\"");
        Expect(attribute(R"("QueueScheduler": "ns3::P4StrictPriorityScheduler[Foo]")"),
               "expected <attribute>=<value>, got \"Foo\"");
        Expect(attribute(R"("QueueScheduler": "ns3::SwitchedEthernetChannel[Framing=Foo]")"),
               "switches[0].attributes.QueueScheduler: expected one of ");
        // ns-3 reports these
        Expect(attribute(R"("Mtu": 70000)"),
               "\"70000\" is not a valid value of ns3::P4SwitchNetDevice::Mtu");
        Expect(attribute(R"("EnableSwap": "yes")"),
               "\"yes\" is not a valid value of ns3::P4SwitchNetDevice::EnableSwap");
        Expect(
            Replace(m, R"("name": "s1")", R"("name": "s1", "attributes": {"PipelineDelay": "5"})"),
            "switches[0].attributes.PipelineDelay: expected a time such as \"10us\"");
        Expect(Replace(m, R"("name": "s1")", R"("name": "s1", "attributes": {"JsonPath": "x"})"),
               "set it with the keys program, flow_table and arch");
        Expect(Replace(m, R"("name": "s1")", R"("name": "s1", "colour": "red")"),
               "switches[0]: unknown key \"colour\"");

        // Hosts
        Expect(Replace(m, hosts, R"(["h1", "h1"])"),
               "hosts[1].name: another switch or host is named \"h1\"");
        Expect(Replace(m, hosts, R"(["s1", "h2"])"), "another switch or host is named \"s1\"");
        Expect(Replace(m, hosts, R"([{"name": "h1", "ip": "10.0.0.1"}, "h2"])"),
               "hosts[0].ip: expected an address with the length of its prefix");
        Expect(Replace(m, hosts, R"([{"name": "h1", "ip": "10.0.0.300/24"}, "h2"])"),
               "hosts[0].ip: \"10.0.0.300\" is not an IPv4 address");
        Expect(Replace(m, hosts, R"([{"name": "h1", "ip": "10.0.0.1/33"}, "h2"])"),
               "the length of the prefix must be 1 to 32");
        Expect(Replace(m, hosts, R"([{"name": "h1", "ip": "10.0.0.0/24"}, "h2"])"),
               "10.0.0.0 is the network or broadcast address");
        Expect(Replace(m, hosts, R"(["h1", {"name": "h2", "ip": "10.0.0.1/24"}])"),
               "hosts[1].ip: host h1 has the address 10.0.0.1 too");
        Expect(Replace(m, hosts, R"(["h1", {"name": "h2", "mac": "00:00:00:00:00:01"}])"),
               "hosts[1].mac: host h1 has the MAC address 00:00:00:00:00:01 too");
        Expect(Replace(m, hosts, R"([{"name": "h1", "mac": 5}, "h2"])"),
               "hosts[0].mac: expected a MAC address such as \"00:00:00:00:00:01\", got a number "
               "(quote MAC addresses in YAML)");
        Expect(Replace(m,
                       hosts,
                       R"([{"name": "h1", "gateway": {"ip": "10.0.1.1",
                            "mac": "00:00:00:00:01:00"}}, "h2"])"),
               "hosts[0].gateway.ip: 10.0.1.1 is not another address in the network of the host");
        Expect(Replace(m, hosts, R"([{"name": "h1", "gateway": {"ip": "10.0.0.9"}}, "h2"])"),
               "hosts[0].gateway: missing key \"mac\"");

        // Links
        Expect(Replace(m, link1, R"({"from": "h3", "to": "s1"})"),
               "links[1].from: no switch or host named \"h3\"");
        Expect(Replace(m, link0, R"({"from": "h1", "to": "h2"})"),
               "links[0]: a link between two hosts, h1 and h2");
        Expect(Replace(m, link0, R"({"from": "s1", "to": "s1"})"), "links[0]: both ends are s1");
        Expect(Replace(m, link1, link1 + ", " + link0),
               "links[2].from: host h1 is on links[0] already");
        Expect(Replace(m, link0, R"({"from": "h1", "from_port": 1, "to": "s1"})"),
               "links[0].from_port: only a switch has ports; h1 is a host");
        Expect(Replace(Replace(m, link0, R"({"from": "h1", "to": "s1", "to_port": 0})"),
                       link1,
                       R"({"from": "h2", "to": "s1", "to_port": 0})"),
               "links[1].to_port: port 0 of s1 is on links[0] already");
        Expect(Replace(m, link1, R"({"from": "h2", "to": "s1", "to_port": 2})"),
               "switches[0]: switch s1 has no link on port 1: the ports of a switch are numbered "
               "from 0 without gaps (links on ports 0, 2)");
        Expect(Replace(m, hosts, R"(["h1", "h2", "h3"])"), "hosts[2]: host h3 has no link");
        Expect(
            Replace(
                m,
                R"("switches": [)",
                R"("switches": [{"name": "s0", "program": "p4sim:examples/p4src/hello/hello.json"}, )"),
            "switches[0]: switch s0 has no link");
        Expect(Replace(m, link0, R"({"from": "h1", "to": "s1", "rate": "1 Gbps"})"),
               "links[0].rate: expected a rate such as \"10Gbps\"");
        Expect(Replace(m, link0, R"({"from": "h1", "to": "s1", "rate": "0Mbps"})"),
               "links[0].rate: must be above 0");
        Expect(Replace(m, link0, R"({"from": "h1", "to": "s1", "framing": "802.3"})"),
               "links[0].framing: expected none or ethernet");
        Expect(Replace(m, R"("links")", R"("link_defaults": {"delay": "fast"}, "links")"),
               "link_defaults.delay: expected a time");

        // Applications
        Expect(app(R"({"type": "ping", "host": "h1"})"),
               "applications[0].type: unknown type \"ping\" (udp-echo-server, udp-echo-client,");
        Expect(app(R"({"host": "h1"})"), "applications[0].type: expected the type");
        Expect(app(R"({"type": "udp-echo-server", "host": "s1", "port": 9})"),
               "applications[0].host: s1 is a switch; applications run on hosts");
        Expect(app(R"({"type": "udp-echo-client", "host": "h1", "to": "h1", "port": 9})"),
               "applications[0].to: the application sends to its own host");
        Expect(app(R"({"type": "udp-echo-client", "host": "h1", "port": 9})"),
               "applications[0]: missing key \"to\"");
        Expect(app(R"({"type": "udp-server", "host": "h1"})"),
               "applications[0]: missing key \"port\"");
        Expect(app(R"({"type": "udp-server", "host": "h1", "port": 0})"),
               "applications[0].port: must be 1 to 65535");
        Expect(app(R"({"type": "udp-server", "host": "h1", "to": "h2", "port": 9})"),
               "applications[0]: unknown key \"to\"");
        Expect(app(R"({"type": "udp-server", "host": "h1", "port": 9, "start": "2s"})"),
               "applications[0].start: the simulation stops before, at 1s");
        Expect(app(R"({"type": "udp-server", "host": "h1", "port": 9, "start": "0.5s",
                       "stop": "0.5s"})"),
               "applications[0].stop: the application stops before it starts");
        Expect(app(R"({"type": "udp-client", "host": "h1", "to": "h2", "port": 9, "size": 8})"),
               "applications[0].size: must be 12 or more (its sequence number and time stamp)");
        Expect(app(R"({"type": "onoff", "host": "h1", "to": "h2", "port": 9})"),
               "applications[0]: missing key \"rate\"");
        Expect(app(R"({"type": "packet-sink", "host": "h1", "port": 9, "protocol": "sctp"})"),
               "applications[0].protocol: expected udp or tcp");

        // Output and parallel runs
        Expect(Replace(m, R"("name": "t")", R"("name": "t", "output": {"pcap": ["h3"]})"),
               "output.pcap[0]: expected the name of a host, got \"h3\"");
        Expect(Replace(m, R"("name": "t")", R"("name": "t", "output": {"pcap": "all"})"),
               "output.pcap: expected true, false or a list of hosts");
        if (!P4Scenario::HasQueueTraces())
        {
            Expect(Replace(m, R"("name": "t")", R"("name": "t", "output": {"queues": true})"),
                   "output.queues: this P4sim has no queue traces");
            Expect(Replace(m,
                           R"("name": "t")",
                           R"("name": "t", "output": {"queue_depth": {"every": "1ms"}})"),
                   "output.queue_depth: this P4sim has no queue traces");
        }
        if (P4Scenario::HasUnison())
        {
            Expect(Replace(m,
                           R"("name": "t")",
                           R"("name": "t", "parallel": {"threads": 2}, "output": {"flows": true})"),
                   "output.flows: flows.csv matches packets of all hosts in one table");
        }
        else
        {
            Expect(Replace(m, R"("name": "t")", R"("name": "t", "parallel": {"threads": 2})"),
                   "parallel.threads: needs the multithreaded simulator of Unison");
        }

        // Topologies
        auto topology = [](const std::string& json) {
            return R"({"version": 0, "stop": "1s", "topology": )" + json + "}";
        };
        Expect(Replace(m,
                       R"("name": "t")",
                       R"("name": "t", "topology": {"type": "star", "hosts": 2})"),
               "switches: the topology makes the switches, hosts and links; leave this key out");
        Expect(topology(R"({"hosts": 2})"), "topology: missing key \"type\"");
        Expect(topology(R"({"type": "ring"})"),
               "topology.type: expected line, star, leaf-spine or fat-tree, got \"ring\"");
        Expect(topology(R"({"type": "line", "switches": 2, "k": 4})"),
               "topology: unknown key \"k\"");
        Expect(topology(R"({"type": "fat-tree", "k": 3})"), "topology.k: must be even, got 3");
        Expect(topology(R"({"type": "fat-tree", "k": 64})"),
               "topology.k: 64 is too large (at most 62)");
        Expect(topology(R"({"type": "leaf-spine", "spines": 0, "leaves": 2, "hosts_per_leaf": 1})"),
               "topology.spines: must be 1 or more");
        Expect(topology(R"({"type": "leaf-spine", "spines": 2, "leaves": 2})"),
               "topology: missing key \"hosts_per_leaf\"");
        Expect(topology(R"({"type": "star", "hosts": 2, "host_links": {"rate": "fast"}})"),
               "topology.host_links.rate: expected a rate");
        Expect(topology(R"({"type": "star", "hosts": 2, "switch_attributes": {"Mtu": "big"}})"),
               "topology.switch_attributes.Mtu: expected a whole number");

        // Routing
        const std::string routed = R"({
          "version": 0, "stop": "1s", "routing": "ecmp",
          "switches": [{"name": "s1"}, {"name": "s2"}],
          "hosts": ["h1", "h2"],
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s2"}, LINK]
        })";
        const std::string joined = Replace(routed, "LINK", R"({"from": "s1", "to": "s2"})");
        Expect(Replace(joined, R"("ecmp")", R"("ospf")"),
               "routing: expected ecmp or single-path, got \"ospf\"");
        Expect(Replace(joined,
                       R"({"name": "s1"})",
                       R"({"name": "s1", "program": "p4sim:examples/p4src/hello/hello.json"})"),
               "switches[0].program: routing fills the tables of its program");
        Expect(Replace(joined, R"({"name": "s2"})", R"({"name": "s2", "arch": "psa"})"),
               "switches[1].arch: the program of routing is a v1model program");
        Expect(Replace(routed, ", LINK", ""),
               "routing: switch s2 has no path to switch s1 and its hosts");
        Expect(Replace(joined, R"("routing": "ecmp")", R"("routing": "ecmp", "static_arp": false)"),
               "static_arp: routing needs static_arp: true, as the program of routing drops ARP");
        Expect(R"({"version": 0, "stop": "1s", "static_arp": false,
                   "topology": {"type": "star", "hosts": 2}})",
               "static_arp: routing needs static_arp: true");

        // Streams
        auto stream = [&m](const std::string& json) {
            return Replace(m, R"("hosts")", R"("streams": [)" + json + R"(], "hosts")");
        };
        const std::string udp9 = R"(["ethernet", "ipv4", {"udp": {"dst_port": 9}}])";
        auto headers = [&stream](const std::string& json) {
            return stream(R"({"from": "h1", "to": "h2", "interval": "1ms", "headers": )" + json +
                          "}");
        };
        Expect(stream(R"({"from": "h3", "to": "h2", "interval": "1ms", "headers": ["ethernet"]})"),
               "streams[0].from: no host named \"h3\"");
        Expect(stream(R"({"from": "h1", "interval": "1ms", "headers": ["ethernet"]})"),
               "streams[0].headers[0].ethernet.dst: give it, or the host the stream goes to (to)");
        Expect(stream(R"({"from": "h1", "to": "h2", "headers": ["ethernet"]})"),
               "streams[0]: give rate or interval, one of them");
        Expect(stream(R"({"from": "h1", "to": "h2", "rate": "1Mbps", "interval": "1ms",
                          "headers": ["ethernet"]})"),
               "streams[0]: give rate or interval, one of them");
        Expect(stream(R"({"from": "h1", "to": "h2", "interval": "1ms", "pattern": "burst",
                          "headers": ["ethernet"]})"),
               "streams[0].pattern: expected constant or poisson, got \"burst\"");
        Expect(stream(R"({"name": "a", "from": "h1", "to": "h2", "interval": "1ms",
                          "headers": ["ethernet"]}, {"name": "a", "from": "h2", "to": "h1",
                          "interval": "1ms", "headers": ["ethernet"]})"),
               "streams[1].name: another stream has the name \"a\"");
        Expect(stream(R"({"from": "h1", "to": "h2", "interval": "1ms", "size": 61,
                          "headers": )" +
                      udp9 + "}"),
               "streams[0].size: must be 62 or more: the headers and the trailer of 20 bytes");
        Expect(headers(R"(["ipv4"])"),
               "streams[0].headers[0]: expected ethernet: the first header is the outer");
        Expect(headers(R"(["ethernet", "ipv6"])"),
               "streams[0].headers[1]: unknown header \"ipv6\"");
        Expect(headers(R"(["ethernet", {"ipv4": {"tll": 8}}])"),
               "streams[0].headers[1].ipv4: unknown key \"tll\"");
        Expect(headers(R"([{"ethernet": {"src": "00:00:00:00:00:09"}}])"),
               "streams[0].headers[0].ethernet.src: the device of the host sends its own MAC");
        Expect(headers(R"([{"ethernet": {"dst": {"list": ["00:00:00:00:00:02"]}}}])"),
               "streams[0].headers[0].ethernet.dst: the device of the host writes the outer");
        Expect(headers(R"(["ethernet", "vlan"])"),
               "streams[0].headers[1].vlan: missing field \"vid\"");
        Expect(headers(R"(["ethernet", {"vlan": {"vid": 5000}}])"),
               "streams[0].headers[1].vlan.vid: 5000 does not fit in 12 bits");
        Expect(headers(R"(["ethernet", "ipv4", "udp"])"),
               "streams[0].headers[2].udp: missing field \"dst_port\"");
        Expect(headers(R"(["ethernet", {"custom": {"fields": [{"name": "a", "bits": 8}]}}])"),
               "streams[0].headers[0].ethernet: give type, the EtherType of the next header "
               "(custom)");
        Expect(
            headers(R"([{"ethernet": {"type": "0x88b5"}},
                           {"custom": {"fields": [{"name": "a", "bits": 12}]}}])"),
            "streams[0].headers[1].custom: its fields have 12 bits, not a whole number of bytes");
        Expect(headers(R"(["ethernet", {"ipv4": {"ttl": {"increment": [9, 8]}}}])"),
               "streams[0].headers[1].ipv4.ttl.increment: the last value is below the first");
        Expect(headers(R"(["ethernet", {"ipv4": {"ttl": {"step": 1}}}])"),
               "streams[0].headers[1].ipv4.ttl: expected a value, or one of {increment");
        Expect(headers(R"(["ethernet", {"ipv4": {"dst": "10.0.0.256"}}])"),
               "streams[0].headers[1].ipv4.dst: \"10.0.0.256\" is not an IPv4 address");
        Expect(headers(R"(["ethernet", {"ipv4": {"ttl": -1}}])"),
               "streams[0].headers[1].ipv4.ttl: expected a whole number, a MAC or IPv4 address, "
               "or hex digits such as \"0x88b5\", got a number below 0 or with a fraction");

        // Checks of the results
        auto expect = [&m](const std::string& json) {
            return Replace(m, R"("hosts")", R"("expect": [)" + json + R"(], "hosts")");
        };
        Expect(Replace(m, R"("hosts")", R"("expect": {"in": "apps"}, "hosts")"),
               "expect: expected a list of checks, got a mapping");
        Expect(expect(R"({"rows": 1})"),
               "expect[0]: missing key \"in\": apps, flows, streams, queues, queue_depth, "
               "counters, registers, int or fct");
        Expect(expect(R"({"in": "logs", "rows": 1})"),
               "expect[0].in: expected apps, flows, streams, queues, queue_depth, counters, "
               "registers, int or fct, got \"logs\"");
        Expect(expect(R"({"in": "streams", "rows": 1})"),
               "expect[0].in: streams.csv is written only for streams");
        Expect(expect(R"({"in": "queues", "rows": 1})"),
               "expect[0].in: queues.csv is written only with output.queues: true");
        Expect(Replace(expect(R"({"in": "flows", "rows": 1})"),
                       R"("hosts")",
                       R"("output": {"flows": false}, "hosts")"),
               "expect[0].in: flows.csv is not written: output.flows is false");
        Expect(expect(R"({"in": "apps"})"),
               "expect[0]: nothing to check: give rows, or a column of apps.csv");
        Expect(expect(R"({"in": "apps", "where": {"type": "udp-echo-client"}})"),
               "expect[0]: nothing to check: give rows, or a column of apps.csv");
        Expect(expect(R"({"in": "apps", "lost_packets": 0})"),
               "expect[0]: unknown key \"lost_packets\": expected in, where, rows, or a column "
               "of apps.csv (app, type, host,");
        Expect(expect(R"({"in": "apps", "where": {"name": "a"}, "rows": 1})"),
               "expect[0].where: apps.csv has no column \"name\" (app, type, host,");
        Expect(expect(R"({"in": "apps", "where": {}, "rows": 1})"),
               "expect[0].where: give a column and its value, or leave where out for all rows");
        Expect(expect(R"({"in": "apps", "where": {"lost": true}, "rows": 1})"),
               "expect[0].where.lost: expected a number, a text, or {min, max}, got true");
        Expect(expect(R"({"in": "apps", "rows": "many"})"),
               "expect[0].rows: expected a number, or {min, max}, got \"many\"");
        Expect(expect(R"({"in": "apps", "lost": {"least": 1}})"),
               "expect[0].lost: unknown key \"least\": expected min and max for each row, or "
               "mean, median, sum or a percentile such as p99 of the column");
        Expect(expect(R"({"in": "apps", "lost": {}})"),
               "expect[0].lost: give min, max, mean, median, sum or a percentile such as p99");
        Expect(expect(R"({"in": "apps", "lost": {"min": 2, "max": 1}})"),
               "expect[0].lost: min is above max");
        Expect(expect(R"({"in": "apps", "lost": {"max": "2"}})"),
               "expect[0].lost.max: expected a number, got \"2\"");
        Expect(expect(R"({"in": "apps", "lost": true})"),
               "expect[0].lost: expected a number, a text, or {min, max}, got true");
        Expect(expect(R"({"in": "apps", "lost": {"p100": 1}})"),
               "expect[0].lost.p100: a percentile p<N> has N above 0 and below 100");
        Expect(expect(R"({"in": "apps", "lost": {"mean": {"least": 1}}})"),
               "expect[0].lost.mean: unknown key \"least\"");
        Expect(expect(R"({"in": "fct", "rows": 1})"),
               "expect[0].in: fct.csv is written only for workloads");

        // TCP and ECN
        auto star = [](const std::string& json) {
            return Replace(STAR, R"("topology")", json + R"(, "topology")");
        };
        Expect(star(R"("tcp": {"congestion": "vegas"})"),
               "tcp.congestion: expected newreno, cubic, dctcp or bbr, got \"vegas\"");
        Expect(star(R"("tcp": {"segment_size": 1449})"),
               "tcp.segment_size: 1449 is too large (at most 1448)");
        Expect(star(R"("tcp": {"min_rto": "5ms"})"),
               "tcp.min_rto: the shortest retransmission timeout (5ms) must be longer than the "
               "delay of an ACK (200ms)");
        Expect(star(R"("tcp": {"min_rto": "5ms", "delayed_ack": "5ms"})"),
               "tcp.min_rto: the shortest retransmission timeout (5ms) must be longer than the "
               "delay of an ACK (5ms)");
        Expect(star(R"("tcp": {"delayed_ack": true})"),
               "tcp.delayed_ack: expected false or a time such as 1ms, got true");
        Expect(star(R"("tcp": {"ecn": "on"})"), "tcp.ecn: expected true or false, got \"on\"");
        Expect(Replace(m, R"("hosts")", R"("ecn": {"threshold": 10}, "hosts")"),
               "ecn: the program of routing marks the packets");
        Expect(star(R"("ecn": {"threshold": 0})"), "ecn.threshold: must be 1 or more");
        Expect(star(R"("ecn": {})"), "ecn: missing key \"threshold\"");

        // Samples of the switches (output.queue_depth, counters, registers)
        auto output = [&star](const std::string& json) { return star(R"("output": )" + json); };
        Expect(output(R"({"queue_depth": "100us"})"),
               "output.queue_depth: expected a mapping, got \"100us\"");
        Expect(output(R"({"queue_depth": {"every": "0s"}})"),
               "output.queue_depth.every: must be longer than 0s");
        Expect(output(R"({"queue_depth": {"every": "1ms", "names": ["x"]}})"),
               "output.queue_depth: unknown key \"names\"");
        Expect(output(R"({"queue_depth": {"every": "1ms", "switches": ["s9"]}})"),
               "output.queue_depth.switches[0]: expected the name of a switch, got \"s9\"");
        Expect(output(R"({"queue_depth": {"every": "1ms", "switches": []}})"),
               "output.queue_depth.switches: expected a list of one or more switches, got an "
               "empty list");
        Expect(output(R"({"counters": {"every": "1ms"}})"),
               "output.counters: missing key \"names\"");
        Expect(output(R"({"counters": {"every": "1ms", "names": []}})"),
               "output.counters.names: expected a list of one or more counters, got an empty "
               "list");
        Expect(output(R"({"counters": {"every": "1ms", "names": [5]}})"),
               "output.counters.names[0]: expected the name of a counter, or {name, index}, got a "
               "number");
        Expect(output(R"({"counters": {"every": "1ms", "names": ["port_rx"]}})"),
               "output.counters.names[0]: the program of switch s1 has no counter \"port_rx\" "
               "(its counters: RouterEgress.port_tx)");
        Expect(output(R"({"registers": {"every": "1ms", "names": ["port_tx"]}})"),
               "output.registers.names[0]: the program of switch s1 has no register "
               "\"port_tx\" (it has none)");
        Expect(output(R"({"counters": {"every": "1ms", "names": [{"index": 3}]}})"),
               "output.counters.names[0]: missing key \"name\"");
        Expect(output(R"({"counters": {"every": "1ms", "names": [{"name": "port_tx",
                                                                  "index": 512}]}})"),
               "output.counters.names[0].index: index 512 is beyond RouterEgress.port_tx of "
               "switch s1, which has 512 (0 to 511)");
        Expect(output(R"({"counters": {"every": "1ms", "names": [{"name": "port_tx",
                                                                  "index": {"min": 3, "max": 1}}]}})"),
               "output.counters.names[0].index: min is above max");
        Expect(output(R"({"counters": {"every": "1ms", "names": [{"name": "port_tx",
                                                                  "index": "all"}]}})"),
               "output.counters.names[0].index: expected an index, or {min, max}, got \"all\"");
        Expect(star(R"("expect": [{"in": "queue_depth", "rows": 1}])"),
               "expect[0].in: queue_depth.csv is written only with output.queue_depth");
        Expect(star(R"("expect": [{"in": "registers", "rows": 1}])"),
               "expect[0].in: registers.csv is written only with output.registers");

        // INT
        auto telemetry = [&star](const std::string& json) { return star(R"("int": )" + json); };
        const std::string flow = R"("flows": [{"from": "h1", "to": "h2", "port": 5000}])";
        Expect(telemetry("{" + flow + "}"), "int: missing key \"collector\"");
        Expect(telemetry(R"({"collector": "h9", )" + flow + "}"),
               "int.collector: no host named \"h9\"");
        Expect(telemetry(R"({"collector": "s1", )" + flow + "}"),
               "int.collector: s1 is a switch; the collector runs on a host");
        Expect(telemetry(R"({"collector": "h3", "flows": []})"),
               "int.flows: expected a list of one or more flows, got an empty list");
        Expect(telemetry(R"({"collector": "h3", "flows": [{"from": "h1", "to": "h1",
                                                          "port": 5000}]})"),
               "int.flows[0].to: the flow goes to its own host");
        Expect(telemetry(R"({"collector": "h3", "flows": [{"from": "h1", "to": "h2"}]})"),
               "int.flows[0]: missing key \"port\"");
        Expect(telemetry(R"({"collector": "h3", "flows": [{"from": "h1", "to": "h2", "port": 5000},
                                                         {"from": "h1", "to": "h2", "port": 5000}]})"),
               "int.flows[1]: watches the same packets as int.flows[0]");
        Expect(telemetry(R"({"collector": "h3", "max_hops": 9, )" + flow + "}"),
               "int.max_hops: 9 is too large (at most 8)");
        Expect(telemetry(R"({"collector": "h3", "port": 0, )" + flow + "}"),
               "int.port: must be 1 or more");
        Expect(star(R"("int": {"collector": "h3", )" + flow + R"(},
                       "applications": [{"type": "udp-server", "host": "h3", "port": 32766}])"),
               "applications[0].port: the INT collector on h3 gets its reports on UDP port "
               "32766 (int.port)");
        Expect(Replace(MINIMAL, R"("stop")", R"("int": {"collector": "h2", "flows": [{"from": "h1",
                                                     "to": "h2", "port": 5000}]}, "stop")"),
               "int: the program of routing adds the telemetry "
               "(tools:p4/ipv4-router-int/ipv4-router-int.json): give routing or a topology");
        Expect(star(R"("expect": [{"in": "int", "rows": 1}])"),
               "expect[0].in: int.csv is written only with int");

        // Workloads
        auto workloads = [&star](const std::string& json) {
            return star(R"("workloads": [)" + json + "]");
        };
        Expect(workloads(R"({"load": 0.5})"), "workloads[0]: give cdf or size, one of them");
        Expect(workloads(R"({"size": 1000, "cdf": "web-search", "load": 0.5})"),
               "workloads[0]: give cdf or size, one of them");
        Expect(workloads(R"({"size": 15, "load": 0.5})"),
               "workloads[0].size: must be 16 or more: each flow starts with a header");
        Expect(workloads(R"({"cdf": "websearch", "load": 0.5})"),
               "workloads[0].cdf: no distribution named \"websearch\" (data-mining, web-search)");
        Expect(workloads(R"({"cdf": "./websearch.txt", "load": 0.5})"),
               "workloads[0].cdf: no file ");
        Expect(workloads(R"({"size": 1000})"), "workloads[0]: missing key \"load\"");
        Expect(workloads(R"({"size": 1000, "load": 1.5})"),
               "workloads[0].load: expected a number above 0 and at most 1");
        Expect(workloads(R"({"size": 1000, "load": 0})"),
               "workloads[0].load: expected a number above 0 and at most 1");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "pattern": "all-to-all"})"),
               "workloads[0].pattern: expected random, permutation or incast, got \"all-to-all\"");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "pattern": "incast"})"),
               "workloads[0]: missing key \"to\"");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "pattern": "incast", "to": "h9"})"),
               "workloads[0].to: no host named \"h9\"");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "to": "h1"})"),
               "workloads[0].to: only incast sends all flows to one host");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "hosts": ["h1"]})"),
               "workloads[0].hosts: a workload needs two hosts or more");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "hosts": ["h1", "s1"]})"),
               "workloads[0].hosts[1]: s1 is a switch; flows run between hosts");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "hosts": ["h1", "h2", "h1"]})"),
               "workloads[0].hosts[2]: h1 is in the list already");
        Expect(workloads(R"({"size": 1000, "load": 0.5, "pattern": "incast", "to": "h3",
                             "hosts": ["h1", "h2"]})"),
               "workloads[0].to: h3 is not one of the hosts of the workload");
        Expect(workloads(R"({"size": 1000, "load": 0.1}, {"size": 1000, "load": 0.1,
                             "port": 7000})"),
               "workloads[1].port: workloads[0] has TCP port 7000; give each workload a port");
        Expect(workloads(R"({"size": 1000, "load": 0.1, "flows": 0})"),
               "workloads[0].flows: must be 1 or more");
        Expect(workloads(R"({"size": 1000, "load": 0.1, "start": "100ms"})"),
               "workloads[0].start: the simulation stops before");
        Expect(workloads(R"({"size": 1000, "load": 0.1, "start": "10ms", "stop": "10ms"})"),
               "workloads[0].stop: the workload stops before it starts");
        Expect(workloads(R"({"name": "w", "size": 1000, "load": 0.1},
                            {"name": "w", "size": 1000, "load": 0.1})"),
               "workloads[1].name: another workload has the name \"w\"");
        Expect(Replace(workloads(R"({"size": 1000, "load": 0.1})"),
                       R"("workloads")",
                       R"("applications": [{"type": "packet-sink", "host": "h2", "port": 7000,
                                            "protocol": "tcp"}], "workloads")"),
               "workloads[0]: applications[0] listens on TCP port 7000 of h2; give the workload");
        Expect(Replace(STAR, R"("topology")", R"("workloads": {}, "topology")"),
               "workloads: expected a list of workloads, got a mapping");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The sizes of flows: a CDF from a file, its mean, and the sizes it gives
 */
class P4FlowSizeCdfTestCase : public TestCase
{
  public:
    P4FlowSizeCdfTestCase()
        : TestCase("P4FlowSizeCdf reads a CDF, and interpolates its sizes linearly")
    {
    }

  private:
    void ExpectError(const std::string& text, const std::string& message)
    {
        std::string error;
        try
        {
            P4FlowSizeCdf::Parse(text);
        }
        catch (const std::invalid_argument& e)
        {
            error = e.what();
        }
        NS_TEST_EXPECT_MSG_EQ(error, message, "the mistake in " << text);
    }

    void DoRun() override
    {
        // The files of cdf/: means from their points (the size between two points is uniform)
        std::map<std::string, double> means{{"web-search", 1711250}, {"data-mining", 12658198.6}};
        for (const auto& [name, mean] : means)
        {
            std::ifstream in(TOOLS_DIR + "/cdf/" + name + ".txt");
            std::ostringstream text;
            text << in.rdbuf();
            P4FlowSizeCdf cdf = P4FlowSizeCdf::Parse(text.str());
            NS_TEST_EXPECT_MSG_EQ_TOL(cdf.Mean(), mean, 0.5, name << ": the mean");
            NS_TEST_EXPECT_MSG_EQ(cdf.GetPoints().front().probability, 0, name);
        }

        P4FlowSizeCdf cdf = P4FlowSizeCdf::Parse("# bytes probability\n"
                                                 "1000 0.5   # half of them have 1000\n"
                                                 "\n"
                                                 "3000 0.75\n"
                                                 "3e3 1\n");
        NS_TEST_EXPECT_MSG_EQ(cdf.GetPoints().size(), 3, "comments and empty lines");
        NS_TEST_EXPECT_MSG_EQ_TOL(cdf.Mean(), 0.5 * 1000 + 0.25 * 2000 + 0.25 * 3000, 1e-9, "mean");
        NS_TEST_EXPECT_MSG_EQ(cdf.Sample(0), 1000, "the first point holds its probability");
        NS_TEST_EXPECT_MSG_EQ(cdf.Sample(0.5), 1000, "at the first point");
        NS_TEST_EXPECT_MSG_EQ(cdf.Sample(0.625), 2000, "half way to the second");
        NS_TEST_EXPECT_MSG_EQ(cdf.Sample(0.8), 3000, "a step up: the size of the point");
        NS_TEST_EXPECT_MSG_EQ(cdf.Sample(1), 3000, "the largest");
        NS_TEST_EXPECT_MSG_EQ(P4FlowSizeCdf::Parse("0 0\n10 1\n").Sample(0), 1, "at least 1 byte");
        P4FlowSizeCdf fixed = P4FlowSizeCdf::Fixed(5000);
        NS_TEST_EXPECT_MSG_EQ(fixed.Sample(0.3), 5000, "a fixed size");
        NS_TEST_EXPECT_MSG_EQ_TOL(fixed.Mean(), 5000, 1e-9, "its mean");

        ExpectError("", "no points: expected lines of bytes and a probability");
        ExpectError("# only a comment\n", "no points: expected lines of bytes and a probability");
        ExpectError("100 0.5\n", "the last probability is not 1");
        ExpectError("100\n", "line 1: expected bytes and a probability, got 1 values");
        ExpectError("100 0.5 7\n", "line 1: expected bytes and a probability, got 3 values");
        ExpectError("100 half\n", "line 1: \"half\" is not a number");
        ExpectError("100 0.5\n50 1\n", "line 2: the size is below the one before");
        ExpectError("100 0.5\n200 0.4\n", "line 2: the probability is below the one before");
        ExpectError("-1 0\n", "line 1: a size is 0 or more, got -1");
        ExpectError("10 1.5\n", "line 1: a probability is between 0 and 1, got 1.5");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The defaults of a scenario: addresses, ports, links and results
 */
class P4ScenarioDefaultsTestCase : public TestCase
{
  public:
    P4ScenarioDefaultsTestCase()
        : TestCase("Load() fills in the defaults of hosts, ports, links and results")
    {
    }

  private:
    void DoRun() override
    {
        P4Scenario scenario;
        scenario.LoadString(Replace(MINIMAL,
                                    R"({"from": "h2", "to": "s1"})",
                                    R"({"from": "s1", "to": "h2", "delay": "5us",
                                        "framing": "ethernet"})"),
                            TOOLS_DIR);
        NS_TEST_EXPECT_MSG_EQ(scenario.GetName(), "t", "name");
        NS_TEST_EXPECT_MSG_EQ(scenario.GetOutputDir(), "p4sim-results/t", "output.dir");
        NS_TEST_EXPECT_MSG_EQ(scenario.GetStopTime(), Seconds(1), "stop");
        const auto& hosts = scenario.GetHosts();
        NS_TEST_ASSERT_MSG_EQ(hosts.size(), 2, "hosts");
        NS_TEST_EXPECT_MSG_EQ(hosts[1].ip, "10.0.0.2", "the default address of the second host");
        NS_TEST_EXPECT_MSG_EQ(hosts[1].prefix, 24, "its prefix");
        NS_TEST_EXPECT_MSG_EQ(hosts[1].mac, "00:00:00:00:00:02", "its MAC address");
        NS_TEST_EXPECT_MSG_EQ(hosts[1].link, 1, "its link");
        const auto& links = scenario.GetLinks();
        NS_TEST_EXPECT_MSG_EQ(links[0].rate, "10Gbps", "the rate of SwitchedEthernetChannel");
        NS_TEST_EXPECT_MSG_EQ(links[0].delay, "0s", "its delay");
        NS_TEST_EXPECT_MSG_EQ(links[0].framing, "None", "its framing");
        NS_TEST_EXPECT_MSG_EQ(links[1].delay, "5us", "a delay of the link");
        NS_TEST_EXPECT_MSG_EQ(links[1].framing, "Ethernet", "a framing of the link");
        NS_TEST_EXPECT_MSG_EQ(links[0].toPort, 0, "the first free port");
        NS_TEST_EXPECT_MSG_EQ(links[1].fromPort, 1, "the next free port");
        NS_TEST_EXPECT_MSG_EQ(links[1].toPort, -1, "a host has no port");
        NS_TEST_EXPECT_MSG_EQ(scenario.GetSwitches()[0].ports, 2, "the ports of the switch");
        NS_TEST_EXPECT_MSG_EQ(scenario.GetSwitches()[0].arch, 0, "v1model");
        NS_TEST_EXPECT_MSG_EQ(scenario.GetSwitches()[0].flowTable, "", "no flow table");

        // A port that a link names is kept, and the others take the lowest free ones
        P4Scenario ports;
        ports.LoadString(Replace(Replace(MINIMAL, R"(["h1", "h2"])", R"(["h1", "h2", "h3"])"),
                                 R"({"from": "h1", "to": "s1"})",
                                 R"({"from": "h1", "to": "s1", "to_port": 1},
                                    {"from": "h3", "to": "s1"})"),
                         TOOLS_DIR);
        NS_TEST_EXPECT_MSG_EQ(ports.GetLinks()[0].toPort, 1, "h1: the port it names");
        NS_TEST_EXPECT_MSG_EQ(ports.GetLinks()[1].toPort, 0, "h3: the lowest free port");
        NS_TEST_EXPECT_MSG_EQ(ports.GetLinks()[2].toPort, 2, "h2: the next free port");
        NS_TEST_EXPECT_MSG_EQ(ports.GetHosts()[2].link, 1, "the link of h3");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The scenario of P4sim's example p4-hello: three hosts on a switch with
 * hello.p4, each sends three echo requests to each other host
 */
class P4ScenarioHelloTestCase : public TestCase
{
  public:
    P4ScenarioHelloTestCase()
        : TestCase("A switch with hello.p4: all echo requests come back, the results are written")
    {
    }

  private:
    void DoRun() override
    {
        std::string clients;
        for (int i = 1; i <= 3; i++)
        {
            for (int j = 1; j <= 3; j++)
            {
                if (i != j)
                {
                    clients += R"(, {"type": "udp-echo-client", "host": "h)" + std::to_string(i) +
                               R"(", "to": "h)" + std::to_string(j) +
                               R"(", "port": 9, "packets": 3, "interval": "100ms", "start": "1s"})";
                }
            }
        }
        std::string json = R"({
          "version": 0, "name": "hello", "stop": "3s",
          "switches": [{"name": "s1", "program": "p4sim:examples/p4src/hello/hello.json",
                        "flow_table": "p4sim:examples/p4src/hello/flowtable.txt"}],
          "hosts": ["h1", "h2", "h3"],
          "link_defaults": {"rate": "1Gbps", "delay": "10us"},
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"},
                    {"from": "h3", "to": "s1"}],
          "applications": [{"type": "udp-echo-server", "host": "h1", "port": 9},
                           {"type": "udp-echo-server", "host": "h2", "port": 9},
                           {"type": "udp-echo-server", "host": "h3", "port": 9})" +
                           clients + R"(],
          "output": {"pcap": ["h1"]}
        })";
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        std::string dir = CreateTempDirFilename("hello");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();

        const auto& results = scenario.GetAppResults();
        NS_TEST_ASSERT_MSG_EQ(results.size(), 9, "nine applications");
        for (uint32_t i = 0; i < 3; i++)
        {
            NS_TEST_EXPECT_MSG_EQ(results[i].rxPackets, 6, "server " << i << ": six requests");
            NS_TEST_EXPECT_MSG_EQ(results[i].txPackets,
                                  -1,
                                  "a server does not count what it sends");
        }
        for (uint32_t i = 3; i < 9; i++)
        {
            NS_TEST_EXPECT_MSG_EQ(results[i].txPackets, 3, "client " << i << ": three requests");
            NS_TEST_EXPECT_MSG_EQ(results[i].rxPackets, 3, "client " << i << ": three replies");
        }

        for (const char* file : {"scenario.json", "run.json", "apps.csv", "flows.csv", "h1.pcap"})
        {
            NS_TEST_EXPECT_MSG_EQ(std::filesystem::is_regular_file(dir + "/" + file),
                                  true,
                                  file << " is written");
        }
        // run.json names the ns-3 release
        std::ifstream runFile(dir + "/run.json");
        std::string run{std::istreambuf_iterator<char>(runFile), std::istreambuf_iterator<char>()};
        std::string ns3 = P4SIM_TOOLS_NS3_MINOR == 99
                              ? "development"
                              : "3." + std::to_string(P4SIM_TOOLS_NS3_MINOR);
        NS_TEST_EXPECT_MSG_NE(run.find("\"ns3\" : \"" + ns3 + "\""),
                              std::string::npos,
                              "run.json: " << run);
        auto apps = ReadCsv(dir + "/apps.csv");
        NS_TEST_ASSERT_MSG_EQ(apps.size(), 10, "apps.csv: a header and nine applications");
        NS_TEST_EXPECT_MSG_EQ(apps[1][Column(apps, "rx_packets")], "6", "server h1");
        NS_TEST_EXPECT_MSG_EQ(apps[1][Column(apps, "tx_packets")], "", "not counted");
        NS_TEST_EXPECT_MSG_EQ(apps[4][Column(apps, "to")], "h2", "client h1 -> h2");
        auto flows = ReadCsv(dir + "/flows.csv");
        NS_TEST_ASSERT_MSG_EQ(flows.size(), 13, "flows.csv: requests and replies of six pairs");
        for (size_t i = 1; i < flows.size(); i++)
        {
            NS_TEST_EXPECT_MSG_EQ(flows[i][Column(flows, "tx_packets")], "3", "flow " << i);
            NS_TEST_EXPECT_MSG_EQ(flows[i][Column(flows, "lost_packets")], "0", "flow " << i);
            NS_TEST_EXPECT_MSG_NE(flows[i][Column(flows, "src_host")], "", "flow " << i);
            // 1 Gbps and 10 us on two links: about 21 us
            int64_t delay = std::stoll(flows[i][Column(flows, "delay_mean_ns")]);
            NS_TEST_EXPECT_MSG_GT(delay, 20000, "flow " << i);
            NS_TEST_EXPECT_MSG_LT(delay, 30000, "flow " << i);
            NS_TEST_EXPECT_MSG_LT_OR_EQ(std::stoll(flows[i][Column(flows, "delay_min_ns")]),
                                        delay,
                                        "flow " << i);
            NS_TEST_EXPECT_MSG_GT_OR_EQ(std::stoll(flows[i][Column(flows, "delay_max_ns")]),
                                        delay,
                                        "flow " << i);
        }
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The scenario of P4sim's example p4-l3-router: three routers with l3_router.p4,
 * hosts in their own networks with a gateway
 */
class P4ScenarioRoutersTestCase : public TestCase
{
  public:
    P4ScenarioRoutersTestCase()
        : TestCase("Three P4 routers: hosts reach each other through their gateways")
    {
    }

  private:
    void DoRun() override
    {
        std::string program = "p4sim:examples/p4src/l3_router/";
        std::string json = R"({
          "version": 0, "name": "l3-routers", "stop": "6s",
          "switches": [
            {"name": "r0", "program": ")" +
                           program + R"(l3_router.json",
             "flow_table": ")" +
                           program + R"(flowtable_0.txt"},
            {"name": "r1", "program": ")" +
                           program + R"(l3_router.json",
             "flow_table": ")" +
                           program + R"(flowtable_1.txt"},
            {"name": "r2", "program": ")" +
                           program + R"(l3_router.json",
             "flow_table": ")" +
                           program + R"(flowtable_2.txt"}],
          "hosts": [
            {"name": "h0", "ip": "10.0.2.2/24", "mac": "00:00:00:00:00:06",
             "gateway": {"ip": "10.0.2.1", "mac": "00:00:00:00:00:05"}},
            {"name": "h1", "ip": "10.0.3.2/24", "mac": "00:00:00:00:00:08",
             "gateway": {"ip": "10.0.3.1", "mac": "00:00:00:00:00:07"}},
            {"name": "h2", "ip": "10.0.4.2/24", "mac": "00:00:00:00:00:0A",
             "gateway": {"ip": "10.0.4.1", "mac": "00:00:00:00:00:09"}}],
          "link_defaults": {"rate": "100Mbps", "delay": "1ms"},
          "links": [
            {"from": "r0", "from_port": 0, "to": "r1", "to_port": 0},
            {"from": "r1", "from_port": 1, "to": "r2", "to_port": 0},
            {"from": "h0", "to": "r0", "to_port": 1},
            {"from": "h1", "to": "r1", "to_port": 2},
            {"from": "h2", "to": "r2", "to_port": 1}],
          "applications": [
            {"type": "udp-echo-server", "host": "h0", "port": 9},
            {"type": "udp-echo-server", "host": "h1", "port": 9},
            {"type": "udp-echo-server", "host": "h2", "port": 9},
            {"type": "udp-echo-client", "host": "h0", "to": "h1", "port": 9, "packets": 3,
             "interval": "1s", "size": 1024, "start": "1s"},
            {"type": "udp-echo-client", "host": "h0", "to": "h2", "port": 9, "packets": 3,
             "interval": "1s", "size": 1024, "start": "1s"},
            {"type": "udp-echo-client", "host": "h1", "to": "h0", "port": 9, "packets": 3,
             "interval": "1s", "size": 1024, "start": "1s"},
            {"type": "udp-echo-client", "host": "h1", "to": "h2", "port": 9, "packets": 3,
             "interval": "1s", "size": 1024, "start": "1s"},
            {"type": "udp-echo-client", "host": "h2", "to": "h0", "port": 9, "packets": 3,
             "interval": "1s", "size": 1024, "start": "1s"},
            {"type": "udp-echo-client", "host": "h2", "to": "h1", "port": 9, "packets": 3,
             "interval": "1s", "size": 1024, "start": "1s"}],
          "output": {"flows": false}
        })";
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        NS_TEST_EXPECT_MSG_EQ(scenario.GetHosts()[2].mac, "00:00:00:00:00:0a", "lower case");
        scenario.SetOutputDir(CreateTempDirFilename("l3-routers"));
        scenario.Build();
        scenario.Run();
        uint32_t replies = 0;
        for (const auto& result : scenario.GetAppResults())
        {
            replies += std::max<int64_t>(0, result.rxPackets);
        }
        // 18 requests to the servers and 18 replies to the clients
        NS_TEST_EXPECT_MSG_EQ(replies, 36, "all requests and replies arrive");
        NS_TEST_EXPECT_MSG_EQ(scenario.GetAppResults()[3].rxPackets, 3, "h0 -> h1: three replies");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The example two-switches: a 10 Mbps link between two switches drops packets
 * of two flows; apps.csv, flows.csv and queues.csv agree on the loss
 */
class P4ScenarioBottleneckTestCase : public TestCase
{
  public:
    P4ScenarioBottleneckTestCase()
        : TestCase("Two switches and a bottleneck: the results agree on loss and delay")
    {
    }

  private:
    void DoRun() override
    {
        std::string json = R"({
          "version": 0, "name": "two-switches", "stop": "4s",
          "switches": [
            {"name": "s1", "program": "p4sim:examples/p4src/hello/hello.json",
             "flow_table": "two-switches/s1.txt"},
            {"name": "s2", "program": "p4sim:examples/p4src/hello/hello.json",
             "flow_table": "two-switches/s2.txt"}],
          "hosts": ["h1", "h2", "h3", "h4"],
          "link_defaults": {"rate": "1Gbps", "delay": "10us"},
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"},
                    {"from": "s1", "to": "s2", "rate": "10Mbps", "delay": "1ms"},
                    {"from": "h3", "to": "s2"}, {"from": "h4", "to": "s2"}],
          "applications": [
            {"type": "udp-server", "host": "h3", "port": 5000},
            {"type": "udp-client", "host": "h1", "to": "h3", "port": 5000, "packets": 2000,
             "interval": "1ms", "size": 1000, "start": "1s"},
            {"type": "packet-sink", "host": "h4", "port": 6000, "protocol": "udp"},
            {"type": "onoff", "host": "h2", "to": "h4", "port": 6000, "protocol": "udp",
             "rate": "4Mbps", "size": 1000, "start": "1.5005s", "stop": "2.5s"}],
          "output": {"flows": true, "queues": QUEUES}
        })";
        bool queues = P4Scenario::HasQueueTraces();
        json = Replace(json, "QUEUES", queues ? "true" : "false");
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR + "/examples/scenarios");
        std::string dir = CreateTempDirFilename("two-switches");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();

        const auto& results = scenario.GetAppResults();
        NS_TEST_EXPECT_MSG_EQ(results[1].txPackets, 2000, "udp-client sends all its packets");
        NS_TEST_EXPECT_MSG_GT(results[0].lost, 0, "udp-server misses some");
        NS_TEST_EXPECT_MSG_EQ(results[0].rxPackets + results[0].lost, 2000, "and counts them");
        NS_TEST_EXPECT_MSG_GT(results[3].txPackets, 0, "onoff sends");

        // flows.csv: the loss of each flow, and the delay of the full queue
        auto flows = ReadCsv(dir + "/flows.csv");
        NS_TEST_ASSERT_MSG_EQ(flows.size(), 3, "two flows");
        std::map<std::string, int64_t> lost;
        for (size_t i = 1; i < flows.size(); i++)
        {
            std::string src = flows[i][Column(flows, "src_host")];
            lost[src] = std::stoll(flows[i][Column(flows, "lost_packets")]);
            // At least the 1 ms of the bottleneck, and some time in its queue
            NS_TEST_EXPECT_MSG_GT(std::stoll(flows[i][Column(flows, "delay_mean_ns")]),
                                  2000000,
                                  "flow from " << src);
        }
        NS_TEST_EXPECT_MSG_EQ(lost["h1"], results[0].lost, "flows.csv and udp-server agree");
        NS_TEST_EXPECT_MSG_EQ(lost["h2"],
                              results[3].txPackets - results[2].rxPackets,
                              "flows.csv and onoff/packet-sink agree");

        if (queues)
        {
            // queues.csv: each lost packet is dropped at the port of s1 to s2
            auto rows = ReadCsv(dir + "/queues.csv");
            int64_t drops = 0;
            int64_t enqueued = 0;
            for (size_t i = 1; i < rows.size(); i++)
            {
                const std::string& event = rows[i][Column(rows, "event")];
                if (event == "drop")
                {
                    drops++;
                    NS_TEST_EXPECT_MSG_EQ(rows[i][Column(rows, "switch")], "s1", "row " << i);
                    NS_TEST_EXPECT_MSG_EQ(rows[i][Column(rows, "port")], "2", "row " << i);
                }
                enqueued += event == "enqueue";
            }
            NS_TEST_EXPECT_MSG_EQ(drops, lost["h1"] + lost["h2"], "the drops are the loss");
            NS_TEST_EXPECT_MSG_GT(enqueued, 0, "enqueue events");
        }
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The topologies: their switches, hosts, addresses and ports
 */
class P4ScenarioTopologyTestCase : public TestCase
{
  public:
    P4ScenarioTopologyTestCase()
        : TestCase("Topologies: switches, hosts, addresses and ports")
    {
    }

  private:
    /// \return a scenario with this topology, loaded
    static std::unique_ptr<P4Scenario> Load(const std::string& topology)
    {
        auto scenario = std::make_unique<P4Scenario>();
        scenario->LoadString(R"({"version": 0, "stop": "1s", "topology": )" + topology + "}",
                             TOOLS_DIR);
        return scenario;
    }

    void DoRun() override
    {
        // A line of three switches with two hosts each
        auto line = Load(R"({"type": "line", "switches": 3, "hosts_per_switch": 2})");
        NS_TEST_EXPECT_MSG_EQ(line->GetSwitches().size(), 3, "line: switches");
        NS_TEST_EXPECT_MSG_EQ(line->GetHosts().size(), 6, "line: hosts");
        NS_TEST_EXPECT_MSG_EQ(line->GetLinks().size(), 8, "line: links");
        NS_TEST_EXPECT_MSG_EQ(line->GetSwitches()[1].ports, 4, "line: s2, two hosts, two switches");
        const auto& h3 = line->GetHosts()[2];
        NS_TEST_EXPECT_MSG_EQ(h3.name, "h3", "line: the hosts count on over the switches");
        NS_TEST_EXPECT_MSG_EQ(h3.ip, "10.0.2.2", "line: the first host of s2");
        NS_TEST_EXPECT_MSG_EQ(h3.gateway, "10.0.2.1", "line: the gateway of s2");
        NS_TEST_EXPECT_MSG_EQ(h3.gatewayMac, "00:00:00:01:00:02", "line: the MAC address of s2");
        NS_TEST_EXPECT_MSG_EQ(line->GetSwitches()[1].routerMac, "00:00:00:01:00:02", "line: s2");
        NS_TEST_EXPECT_MSG_EQ(Ports(*line, "s1", "s2"), "2 2", "line: s1 to s2");
        NS_TEST_EXPECT_MSG_EQ(Ports(*line, "s2", "s3"), "3 2", "line: s2 to s3");
        NS_TEST_EXPECT_MSG_EQ(line->GetRouting(), "ecmp", "line: routing by default");
        NS_TEST_EXPECT_MSG_NE(
            line->GetSwitches()[0].program.find("p4/ipv4-router/ipv4-router.json"),
            std::string::npos,
            "line: the program of routing");

        // A star
        auto star = Load(R"({"type": "star", "hosts": 3})");
        NS_TEST_EXPECT_MSG_EQ(star->GetSwitches().size(), 1, "star: one switch");
        NS_TEST_EXPECT_MSG_EQ(star->GetSwitches()[0].ports, 3, "star: three hosts");
        NS_TEST_EXPECT_MSG_EQ(star->GetHosts()[2].ip, "10.0.1.4", "star: h3");

        // Leaf-spine, with the settings of the links and switches
        auto ls = Load(R"({"type": "leaf-spine", "spines": 2, "leaves": 3, "hosts_per_leaf": 2,
                           "host_links": {"rate": "1Gbps"},
                           "switch_links": {"rate": "40Gbps", "delay": "1us"},
                           "switch_attributes": {"QueueBufferSize": 64}})");
        const auto& switches = ls->GetSwitches();
        NS_TEST_ASSERT_MSG_EQ(switches.size(), 5, "leaf-spine: switches");
        NS_TEST_EXPECT_MSG_EQ(switches[0].name, "spine1", "leaf-spine: the spines first");
        NS_TEST_EXPECT_MSG_EQ(switches[4].name, "leaf3", "leaf-spine: then the leaves");
        NS_TEST_EXPECT_MSG_EQ(ls->GetHosts().size(), 6, "leaf-spine: hosts");
        NS_TEST_EXPECT_MSG_EQ(ls->GetLinks().size(), 12, "leaf-spine: links");
        NS_TEST_EXPECT_MSG_EQ(switches[2].ports, 4, "leaf-spine: leaf1, two hosts, two spines");
        NS_TEST_EXPECT_MSG_EQ(switches[0].ports, 3, "leaf-spine: spine1, three leaves");
        NS_TEST_EXPECT_MSG_EQ(Ports(*ls, "leaf2", "spine2"), "3 1", "leaf-spine: leaf2 to spine2");
        NS_TEST_EXPECT_MSG_EQ(ls->GetHosts()[2].ip, "10.0.2.2", "leaf-spine: h3 on leaf2");
        for (const auto& link : ls->GetLinks())
        {
            bool fabric = link.from.rfind("leaf", 0) == 0;
            std::string rate = fabric ? "40Gbps" : "1Gbps";
            std::string delay = fabric ? "1us" : "0s";
            NS_TEST_EXPECT_MSG_EQ(link.rate, rate, link.from);
            NS_TEST_EXPECT_MSG_EQ(link.delay, delay, link.from);
        }
        NS_TEST_ASSERT_MSG_EQ(switches[3].attributes.size(), 1, "leaf-spine: switch_attributes");
        NS_TEST_EXPECT_MSG_EQ(switches[3].attributes[0].first, "QueueBufferSize", "leaf2");
        NS_TEST_EXPECT_MSG_EQ(switches[3].attributes[0].second, "64", "leaf2");

        // A fat tree, k = 4
        auto ft = Load(R"({"type": "fat-tree", "k": 4})");
        NS_TEST_ASSERT_MSG_EQ(ft->GetSwitches().size(), 20, "fat tree: 4 core, 8 agg, 8 edge");
        NS_TEST_EXPECT_MSG_EQ(ft->GetSwitches()[0].name, "core1", "fat tree: core first");
        NS_TEST_EXPECT_MSG_EQ(ft->GetSwitches()[4].name, "agg1", "fat tree: then aggregation");
        NS_TEST_EXPECT_MSG_EQ(ft->GetSwitches()[12].name, "edge1", "fat tree: then edge");
        NS_TEST_EXPECT_MSG_EQ(ft->GetHosts().size(), 16, "fat tree: hosts");
        NS_TEST_EXPECT_MSG_EQ(ft->GetLinks().size(), 48, "fat tree: links");
        for (const auto& sw : ft->GetSwitches())
        {
            NS_TEST_EXPECT_MSG_EQ(sw.ports, 4, "fat tree: k ports, " << sw.name);
        }
        NS_TEST_EXPECT_MSG_EQ(ft->GetHosts()[15].ip, "10.3.1.3", "fat tree: h16, pod 3, edge 1");
        NS_TEST_EXPECT_MSG_EQ(Ports(*ft, "edge1", "agg2"), "3 0", "fat tree: edge1 to agg2");
        NS_TEST_EXPECT_MSG_EQ(Ports(*ft, "agg2", "core3"), "2 0", "fat tree: agg2 to core3");
        NS_TEST_EXPECT_MSG_EQ(Ports(*ft, "agg8", "core4"), "3 3", "fat tree: agg8 to core4");
    }

    /// \return the ports of the link between switches \p a and \p b: "<port of a> <port of b>"
    static std::string Ports(const P4Scenario& scenario, const std::string& a, const std::string& b)
    {
        for (const auto& link : scenario.GetLinks())
        {
            if (link.from == a && link.to == b)
            {
                return std::to_string(link.fromPort) + " " + std::to_string(link.toPort);
            }
            if (link.from == b && link.to == a)
            {
                return std::to_string(link.toPort) + " " + std::to_string(link.fromPort);
            }
        }
        return "no link";
    }
};

/**
 * \ingroup p4sim-tools-tests
 * Routing: the tables it makes for the program of routing
 */
class P4ScenarioRoutesTestCase : public TestCase
{
  public:
    P4ScenarioRoutesTestCase()
        : TestCase("Routing: the tables of the switches, with ECMP and with single paths")
    {
    }

  private:
    void Contains(const std::string& routes, const std::string& entry, const std::string& sw)
    {
        NS_TEST_EXPECT_MSG_NE(routes.find(entry + "\n"),
                              std::string::npos,
                              sw << ": no \"" << entry << "\" in\n"
                                 << routes);
    }

    void DoRun() override
    {
        // spine1, spine2, leaf1 and leaf2 have the MAC addresses 00:00:00:01:00:01 to :04
        const std::string ls = R"({"version": 0, "stop": "1s", ROUTING
          "topology": {"type": "leaf-spine", "spines": 2, "leaves": 2, "hosts_per_leaf": 1}})";
        P4Scenario ecmp;
        ecmp.LoadString(Replace(ls, "ROUTING", ""), TOOLS_DIR);
        const std::string& leaf1 = ecmp.GetSwitches()[2].routes;
        Contains(leaf1,
                 "table_add ipv4_lpm forward 10.0.1.2/32 => 00:00:00:01:00:03 00:00:00:00:00:01 0",
                 "leaf1: its host");
        // Group 1 of a leaf: 16 entries for each spine, in an order of the leaf. Spine n is on
        // port n of the leaf; leaf n has the MAC address 00:00:00:01:00:0<n+2>
        auto order = [this](const std::string& routes, uint32_t leaf) {
            std::string spines; // the spine of each entry
            for (uint32_t slot = 0; slot < 32; slot++)
            {
                const std::string entry = "table_add ecmp_nhop forward 1 " +
                                          std::to_string(slot) + " => 00:00:00:01:00:0" +
                                          std::to_string(leaf + 2) + " 00:00:00:01:00:0";
                const bool one = routes.find(entry + "1 1\n") != std::string::npos;
                const bool two = routes.find(entry + "2 2\n") != std::string::npos;
                NS_TEST_EXPECT_MSG_EQ((one != two),
                                      true,
                                      "leaf" << leaf << ": entry " << slot << " of group 1");
                spines += one ? '1' : '2';
            }
            NS_TEST_EXPECT_MSG_EQ(std::count(spines.begin(), spines.end(), '1'),
                                  std::ptrdiff_t(16),
                                  "leaf" << leaf << ": spine1 in 16 entries, " << spines);
            return spines;
        };
        const std::string order1 = order(leaf1, 1);
        const std::string order2 = order(ecmp.GetSwitches()[3].routes, 2);
        NS_TEST_EXPECT_MSG_NE(order1, order2, "leaf1 and leaf2: entries in an order of their own");
        Contains(leaf1, "table_add ipv4_lpm ecmp_select 10.0.2.0/24 => 1 32", "leaf1: to leaf2");
        const std::string& spine1 = ecmp.GetSwitches()[0].routes;
        Contains(spine1,
                 "table_add ipv4_lpm forward 10.0.1.0/24 => 00:00:00:01:00:01 00:00:00:01:00:03 0",
                 "spine1: to leaf1");
        Contains(spine1,
                 "table_add ipv4_lpm forward 10.0.2.0/24 => 00:00:00:01:00:01 00:00:00:01:00:04 1",
                 "spine1: to leaf2");

        // Single paths: the destinations take turns among the next hops
        P4Scenario single;
        single.LoadString(Replace(ls, "ROUTING", R"("routing": "single-path",)"), TOOLS_DIR);
        const std::string& leaf1Single = single.GetSwitches()[2].routes;
        NS_TEST_EXPECT_MSG_EQ(leaf1Single.find("ecmp"), std::string::npos, "single-path: no ECMP");
        Contains(leaf1Single,
                 "table_add ipv4_lpm forward 10.0.2.0/24 => 00:00:00:01:00:03 00:00:00:01:00:02 2",
                 "single-path: leaf2 by spine2");

        // A network of the scenario: hosts of one network on two switches, routed by address
        P4Scenario own;
        own.LoadString(R"({"version": 0, "stop": "1s", "routing": "ecmp",
          "switches": [{"name": "s1"}, {"name": "s2"}],
          "hosts": ["h1", "h2"],
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s2"},
                    {"from": "s1", "to": "s2"}]})",
                       TOOLS_DIR);
        const std::string& s1 = own.GetSwitches()[0].routes;
        Contains(s1,
                 "table_add ipv4_lpm forward 10.0.0.1/32 => 00:00:00:01:00:01 00:00:00:00:00:01 0",
                 "s1: h1");
        Contains(s1,
                 "table_add ipv4_lpm forward 10.0.0.2/32 => 00:00:00:01:00:01 00:00:00:01:00:02 1",
                 "s1: h2, by its address, as h1 is in its network");
    }
};

/// \return udp-echo clients for \p pairs (from, to), a millisecond apart so that their
/// packets do not wait for each other, and udp-echo servers on \p servers
std::string
EchoApplications(const std::vector<std::pair<std::string, std::string>>& pairs,
                 const std::vector<std::string>& servers,
                 uint32_t packets)
{
    std::string apps;
    for (const auto& host : servers)
    {
        apps += R"({"type": "udp-echo-server", "host": ")" + host + R"(", "port": 9},)";
    }
    for (size_t i = 0; i < pairs.size(); i++)
    {
        apps += R"({"type": "udp-echo-client", "host": ")" + pairs[i].first + R"(", "to": ")" +
                pairs[i].second + R"(", "port": 9, "packets": )" + std::to_string(packets) +
                R"(, "interval": "100ms", "start": ")" + std::to_string(1000 + i) + R"(ms"},)";
    }
    apps.pop_back();
    return "[" + apps + "]";
}

/**
 * \ingroup p4sim-tools-tests
 * A leaf-spine network with ECMP, end to end
 */
class P4ScenarioLeafSpineTestCase : public TestCase
{
  public:
    P4ScenarioLeafSpineTestCase()
        : TestCase("Leaf-spine with ECMP: the hosts reach the other leaves over both spines")
    {
    }

  private:
    void DoRun() override
    {
        // Each host echoes with each host on another leaf
        std::vector<std::string> hosts;
        std::vector<std::pair<std::string, std::string>> pairs;
        for (uint32_t i = 1; i <= 6; i++)
        {
            hosts.push_back("h" + std::to_string(i));
            for (uint32_t j = 1; j <= 6; j++)
            {
                if ((i - 1) / 2 != (j - 1) / 2)
                {
                    pairs.emplace_back("h" + std::to_string(i), "h" + std::to_string(j));
                }
            }
        }
        bool queues = P4Scenario::HasQueueTraces();
        std::string json = R"({"version": 0, "name": "leaf-spine", "stop": "2s",
          "topology": {"type": "leaf-spine", "spines": 2, "leaves": 3, "hosts_per_leaf": 2},
          "link_defaults": {"rate": "1Gbps", "delay": "10us"},
          "applications": APPS,
          "output": {"queues": QUEUES}})";
        json = Replace(json, "APPS", EchoApplications(pairs, hosts, 2));
        json = Replace(json, "QUEUES", queues ? "true" : "false");
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        std::string dir = CreateTempDirFilename("leaf-spine");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();

        const auto& results = scenario.GetAppResults();
        NS_TEST_ASSERT_MSG_EQ(results.size(), 6 + 24, "six servers, 24 clients");
        for (uint32_t i = 6; i < results.size(); i++)
        {
            NS_TEST_EXPECT_MSG_EQ(results[i].rxPackets, 2, "client " << i << ": two replies");
        }
        auto flows = ReadCsv(dir + "/flows.csv");
        NS_TEST_EXPECT_MSG_EQ(flows.size(), 1 + 48, "flows.csv: requests and replies");
        for (size_t i = 1; i < flows.size(); i++)
        {
            NS_TEST_EXPECT_MSG_EQ(flows[i][Column(flows, "lost_packets")], "0", "flow " << i);
        }
        const auto& files = scenario.GetOutputFiles();
        for (const char* file : {"network.json", "tables/"})
        {
            NS_TEST_EXPECT_MSG_EQ(std::count(files.begin(), files.end(), file), 1, file);
        }
        NS_TEST_EXPECT_MSG_EQ(std::filesystem::is_regular_file(dir + "/tables/leaf1.txt"),
                              true,
                              "the table of leaf1");

        if (queues)
        {
            // ECMP: both spines forward packets
            auto rows = ReadCsv(dir + "/queues.csv");
            std::map<std::string, uint32_t> enqueued;
            for (size_t i = 1; i < rows.size(); i++)
            {
                if (rows[i][Column(rows, "event")] == "enqueue")
                {
                    enqueued[rows[i][Column(rows, "switch")]]++;
                }
            }
            NS_TEST_EXPECT_MSG_GT(enqueued["spine1"], 0, "spine1 forwards");
            NS_TEST_EXPECT_MSG_GT(enqueued["spine2"], 0, "spine2 forwards");
        }

        // network.json is the network of the scenario: with routing, it makes the same tables
        Json::Value network;
        std::ifstream in(dir + "/network.json");
        in >> network;
        network["version"] = 0;
        network["stop"] = "1s";
        network["routing"] = "ecmp";
        network["link_defaults"]["rate"] = "1Gbps";
        P4Scenario again;
        again.LoadString(Json::writeString(Json::StreamWriterBuilder(), network), TOOLS_DIR);
        NS_TEST_ASSERT_MSG_EQ(again.GetSwitches().size(), 5, "network.json: switches");
        for (uint32_t s = 0; s < 5; s++)
        {
            NS_TEST_EXPECT_MSG_EQ(again.GetSwitches()[s].routes,
                                  scenario.GetSwitches()[s].routes,
                                  "network.json: the routes of " << again.GetSwitches()[s].name);
        }
    }
};

/**
 * \ingroup p4sim-tools-tests
 * A line and a fat tree, end to end: the packets take the shortest paths
 */
class P4ScenarioPathsTestCase : public TestCase
{
  public:
    P4ScenarioPathsTestCase()
        : TestCase("Line and fat tree: the packets take the shortest paths")
    {
    }

  private:
    /// \return the mean delay of the flow from host \p from to host \p to in flows.csv
    static int64_t Delay(const std::vector<std::vector<std::string>>& flows,
                         const std::string& from,
                         const std::string& to)
    {
        for (size_t i = 1; i < flows.size(); i++)
        {
            if (flows[i][Column(flows, "src_host")] == from &&
                flows[i][Column(flows, "dst_host")] == to)
            {
                return std::stoll(flows[i][Column(flows, "delay_mean_ns")]);
            }
        }
        return -1;
    }

    /// Run a scenario of this topology and applications; \return flows.csv
    std::vector<std::vector<std::string>> Run(const std::string& name,
                                              const std::string& topology,
                                              const std::string& routing,
                                              const std::string& applications)
    {
        std::string json = R"({"version": 0, "name": ")" + name + R"(", "stop": "2s",
          "routing": ")" + routing +
                           R"(", "topology": )" + topology + R"(,
          "link_defaults": {"rate": "1Gbps", "delay": "10us"},
          "applications": )" +
                           applications + "}";
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        std::string dir = CreateTempDirFilename(name);
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();
        const auto& results = scenario.GetAppResults();
        for (uint32_t i = 0; i < results.size(); i++)
        {
            if (scenario.GetApplications()[i].type == "udp-echo-client")
            {
                NS_TEST_EXPECT_MSG_EQ(results[i].rxPackets, 1, name << ": client " << i);
            }
        }
        return ReadCsv(dir + "/flows.csv");
    }

    void DoRun() override
    {
        // A line of three switches, one host each: 4 links from h1 to h3
        auto line = Run("line",
                        R"({"type": "line", "switches": 3})",
                        "single-path",
                        EchoApplications({{"h1", "h3"}, {"h3", "h2"}}, {"h1", "h2", "h3"}, 1));
        int64_t lineDelay = Delay(line, "h1", "h3");
        NS_TEST_EXPECT_MSG_GT(lineDelay, 40000, "line: four links of 10 us");
        NS_TEST_EXPECT_MSG_LT(lineDelay, 50000, "line: four links of 10 us");

        // A fat tree: 2 links to h2 (its edge), 4 to h3 (its pod), 6 to h5 and h16
        auto tree = Run("fat-tree",
                        R"({"type": "fat-tree", "k": 4})",
                        "ecmp",
                        EchoApplications({{"h1", "h2"}, {"h1", "h3"}, {"h1", "h5"}, {"h1", "h16"}},
                                         {"h2", "h3", "h5", "h16"},
                                         1));
        int64_t edge = Delay(tree, "h1", "h2");
        int64_t pod = Delay(tree, "h1", "h3");
        int64_t core = Delay(tree, "h1", "h5");
        NS_TEST_EXPECT_MSG_GT(edge, 20000, "fat tree: two links to h2");
        NS_TEST_EXPECT_MSG_LT(edge, 30000, "fat tree: two links to h2");
        NS_TEST_EXPECT_MSG_GT(pod, 40000, "fat tree: four links to h3");
        NS_TEST_EXPECT_MSG_LT(pod, 50000, "fat tree: four links to h3");
        NS_TEST_EXPECT_MSG_GT(core, 60000, "fat tree: six links to h5");
        NS_TEST_EXPECT_MSG_LT(core, 70000, "fat tree: six links to h5");
        NS_TEST_EXPECT_MSG_EQ(Delay(tree, "h1", "h16"), core, "fat tree: six links to h16");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The frames of streams, byte by byte
 */
class P4StreamFramesTestCase : public TestCase
{
  public:
    P4StreamFramesTestCase()
        : TestCase("Streams: the bytes of their frames, field by field")
    {
    }

  private:
    void DoRun() override
    {
        std::string json = Replace(MINIMAL, R"("hosts")", R"("streams": [
          {"name": "vx", "from": "h1", "to": "h2", "interval": "1ms", "size": 128,
           "headers": ["ethernet", "ipv4", {"udp": {"src_port": {"increment": [1000, 1001]}}},
                       {"vxlan": {"vni": 100}},
                       {"ethernet": {"src": "02:00:00:00:00:0a", "dst": "02:00:00:00:00:0b"}},
                       {"ipv4": {"src": "192.168.0.1", "dst": "192.168.0.2", "ttl": 8}},
                       {"udp": {"src_port": 5000, "dst_port": 6000}}]},
          {"name": "tagged", "from": "h2", "to": "h1", "interval": "1ms",
           "headers": ["ethernet", {"vlan": {"vid": 10, "pcp": 5, "type": "0x88b5"}},
                       {"custom": {"fields": [
                         {"name": "a", "bits": 4, "value": 3},
                         {"name": "b", "bits": 12, "value": {"list": [1, 2]}},
                         {"name": "c", "bits": 16, "value": {"random": [7, 7]}}]}}]}],
          "hosts")");
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        const auto& streams = scenario.GetStreams();
        NS_TEST_ASSERT_MSG_EQ(streams.size(), 2, "two streams");

        // Outer IPv4, UDP, VXLAN, inner Ethernet, IPv4 and UDP, padding, trailer
        // (expected bytes computed apart from the generator)
        const P4TrafficTemplate& vx = streams[0].frames;
        NS_TEST_EXPECT_MSG_EQ(vx.destination,
                              Mac48Address("00:00:00:00:00:02"),
                              "vx: to h2 itself, in the network of h1");
        NS_TEST_EXPECT_MSG_EQ(vx.etherType, 0x0800, "vx: IPv4");
        NS_TEST_EXPECT_MSG_EQ(vx.frameSize, 128, "vx: size");
        NS_TEST_EXPECT_MSG_EQ(
            Hex(vx.Frame(0, 1000, nullptr)),
            "4500007200000000401166790a0000010a00000203e812b5005e000008000000000064000200000000"
            "0b02000000000a080045000040000000000811315ac0a80001c0a8000213881770002c000000000000"
            "000000000000000000000000000000000000000000000000000003e850345354",
            "vx: frame 0");
        NS_TEST_EXPECT_MSG_EQ(
            Hex(vx.Frame(1, 2000, nullptr)),
            "4500007200010000401166780a0000010a00000203e912b5005e000008000000000064000200000000"
            "0b02000000000a0800450000400001000008113159c0a80001c0a8000213881770002c000000000000"
            "000000000000000000000000000000000000000100000000000007d050345354",
            "vx: frame 1, with the next source port and identifications");

        // A VLAN tag and a custom header of 4 + 12 + 16 bits; no padding
        const P4TrafficTemplate& tagged = streams[1].frames;
        Ptr<UniformRandomVariable> random = CreateObject<UniformRandomVariable>();
        NS_TEST_EXPECT_MSG_EQ(tagged.etherType, 0x8100, "tagged: a VLAN tag follows");
        NS_TEST_EXPECT_MSG_EQ(tagged.frameSize, 14 + 8 + 20, "tagged: headers and trailer");
        NS_TEST_EXPECT_MSG_EQ(Hex(tagged.Frame(0, 5, random)),
                              "a00a88b5300100070000000100000000000000000000000550345354",
                              "tagged: frame 0");
        NS_TEST_EXPECT_MSG_EQ(Hex(tagged.Frame(1, 6, random)),
                              "a00a88b5300200070000000100000001000000000000000650345354",
                              "tagged: frame 1, the next value of the list");

        // The trailer, as a receiver reads it
        std::vector<uint8_t> bytes = vx.Frame(7, 123456789, nullptr);
        P4TrafficTemplate::Trailer trailer;
        NS_TEST_EXPECT_MSG_EQ(
            P4TrafficTemplate::ReadTrailer(Create<Packet>(bytes.data(), bytes.size()), &trailer),
            true,
            "a frame of a stream");
        NS_TEST_EXPECT_MSG_EQ(trailer.stream, 0, "its stream");
        NS_TEST_EXPECT_MSG_EQ(trailer.sequence, 7, "its number");
        NS_TEST_EXPECT_MSG_EQ(trailer.sentNs, 123456789, "when it was sent");
        bytes.back() ^= 1;
        NS_TEST_EXPECT_MSG_EQ(
            P4TrafficTemplate::ReadTrailer(Create<Packet>(bytes.data(), bytes.size()), &trailer),
            false,
            "another frame");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * Streams through a switch with hello.p4, which forwards any frame by MAC address
 */
class P4StreamSwitchTestCase : public TestCase
{
  public:
    P4StreamSwitchTestCase()
        : TestCase("Streams through a switch: a custom header, Poisson, results, no ICMP")
    {
    }

  private:
    void DoRun() override
    {
        std::string json = R"({"version": 0, "name": "l2", "stop": "3s",
          "switches": [{"name": "s1", "program": "p4sim:examples/p4src/hello/hello.json",
                        "flow_table": "p4sim:examples/p4src/hello/flowtable.txt"}],
          "hosts": ["h1", "h2", "h3"],
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"},
                    {"from": "h3", "to": "s1"}],
          "link_defaults": {"rate": "1Gbps", "delay": "10us"},
          "streams": [
            {"name": "tagged", "from": "h1", "to": "h2", "interval": "1ms", "packets": 100,
             "start": "1s", "size": 100,
             "headers": ["ethernet", {"vlan": {"vid": 10, "type": "0x88b5"}},
                         {"custom": {"fields": [{"name": "kind", "bits": 8, "value": 1},
                           {"name": "id", "bits": 24, "value": {"increment": [0, 1000]}}]}}]},
            {"name": "poisson", "from": "h3", "to": "h1", "rate": "8Mbps", "size": 1000,
             "pattern": "poisson", "start": "1s", "stop": "2s",
             "headers": ["ethernet", "ipv4", {"udp": {"dst_port": 7}}]}]})";
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        std::string dir = CreateTempDirFilename("streams-l2");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();

        const auto& results = scenario.GetStreamResults();
        NS_TEST_ASSERT_MSG_EQ(results.size(), 2, "two streams");
        const auto& tagged = results[0];
        NS_TEST_EXPECT_MSG_EQ(tagged.txPackets, 100, "tagged: packets");
        NS_TEST_EXPECT_MSG_EQ(tagged.rxPackets, 100, "tagged: all arrive");
        NS_TEST_EXPECT_MSG_EQ(tagged.txBytes, 100 * 100, "tagged: bytes sent");
        NS_TEST_EXPECT_MSG_EQ(tagged.rxBytes, 100 * 100, "tagged: bytes received");
        NS_TEST_EXPECT_MSG_EQ(tagged.reordered, 0, "tagged: in order");
        NS_TEST_EXPECT_MSG_EQ(tagged.delayMin, tagged.delayMax, "tagged: nothing in its way");
        NS_TEST_EXPECT_MSG_GT(tagged.delayMin, 20000, "tagged: two links of 10 us");
        NS_TEST_EXPECT_MSG_EQ(tagged.firstTx, 1000000000, "tagged: starts at 1 s");

        // 8 Mbps of 1000-byte frames: 1000 a second on average
        const auto& poisson = results[1];
        NS_TEST_EXPECT_MSG_GT(poisson.txPackets, 900, "poisson: about 1000 frames");
        NS_TEST_EXPECT_MSG_LT(poisson.txPackets, 1100, "poisson: about 1000 frames");
        NS_TEST_EXPECT_MSG_EQ(poisson.rxPackets, poisson.txPackets, "poisson: all arrive");

        auto streams = ReadCsv(dir + "/streams.csv");
        NS_TEST_ASSERT_MSG_EQ(streams.size(), 3, "streams.csv: two streams");
        NS_TEST_EXPECT_MSG_EQ(streams[1][Column(streams, "name")], "tagged", "streams.csv");
        NS_TEST_EXPECT_MSG_EQ(streams[1][Column(streams, "rx_packets")], "100", "streams.csv");
        NS_TEST_EXPECT_MSG_EQ(streams[2][Column(streams, "lost_packets")], "0", "streams.csv");
        // h1 took the UDP of the frames of poisson: no ICMP, and no flows in flows.csv
        NS_TEST_EXPECT_MSG_EQ(ReadCsv(dir + "/flows.csv").size(), 1, "flows.csv: no flows");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * VXLAN between the hosts of a leaf-spine network with ECMP
 */
class P4StreamVxlanTestCase : public TestCase
{
  public:
    P4StreamVxlanTestCase()
        : TestCase("VXLAN over leaf-spine: the outer source port spreads frames over the spines")
    {
    }

  private:
    void DoRun() override
    {
        bool queues = P4Scenario::HasQueueTraces();
        std::string json = R"({"version": 0, "name": "vxlan", "stop": "2s",
          "topology": {"type": "leaf-spine", "spines": 2, "leaves": 2, "hosts_per_leaf": 1},
          "link_defaults": {"rate": "1Gbps", "delay": "10us"},
          "streams": [{"name": "tenant", "from": "h1", "to": "h2", "interval": "100us",
                       "packets": 1000, "start": "1s", "size": 200,
                       "headers": ["ethernet", "ipv4",
                                   {"udp": {"src_port": {"random": [49152, 65535]}}},
                                   {"vxlan": {"vni": 7}},
                                   {"ethernet": {"src": "02:00:00:00:00:01",
                                                 "dst": "02:00:00:00:00:02"}},
                                   {"ipv4": {"src": "192.168.0.1", "dst": "192.168.0.2"}},
                                   {"udp": {"src_port": 1, "dst_port": 2}}]}],
          "output": {"queues": QUEUES}})";
        json = Replace(json, "QUEUES", queues ? "true" : "false");
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        NS_TEST_EXPECT_MSG_EQ(scenario.GetStreams()[0].frames.destination,
                              Mac48Address("00:00:00:01:00:03"),
                              "to the gateway of h1, leaf1");
        std::string dir = CreateTempDirFilename("streams-vxlan");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();

        const auto& result = scenario.GetStreamResults()[0];
        NS_TEST_EXPECT_MSG_EQ(result.txPackets, 1000, "frames sent");
        NS_TEST_EXPECT_MSG_EQ(result.rxPackets, 1000, "all arrive");
        NS_TEST_EXPECT_MSG_EQ(ReadCsv(dir + "/flows.csv").size(), 1, "flows.csv: no ICMP");
        if (queues)
        {
            auto rows = ReadCsv(dir + "/queues.csv");
            std::map<std::string, uint32_t> enqueued;
            for (size_t i = 1; i < rows.size(); i++)
            {
                if (rows[i][Column(rows, "event")] == "enqueue")
                {
                    enqueued[rows[i][Column(rows, "switch")]]++;
                }
            }
            NS_TEST_EXPECT_MSG_GT(enqueued["spine1"], 300, "spine1 forwards some");
            NS_TEST_EXPECT_MSG_GT(enqueued["spine2"], 300, "spine2 forwards some");
        }
    }
};

/**
 * \ingroup p4sim-tools-tests
 * Two paths with different delays: the receiver counts the frames out of order
 */
class P4StreamReorderTestCase : public TestCase
{
  public:
    P4StreamReorderTestCase()
        : TestCase("Two paths of different delays: the receiver counts reordered frames")
    {
    }

  private:
    void DoRun() override
    {
        std::string json = R"({"version": 0, "name": "reorder", "stop": "2s", "routing": "ecmp",
          "switches": [{"name": "s1"}, {"name": "s2"}],
          "hosts": ["h1", "h2"],
          "link_defaults": {"rate": "1Gbps"},
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s2"},
                    {"from": "s1", "to": "s2", "delay": "1us"},
                    {"from": "s1", "to": "s2", "delay": "100us"}],
          "streams": [{"from": "h1", "to": "h2", "interval": "10us", "packets": 200,
                       "start": "1s",
                       "headers": ["ethernet", "ipv4",
                                   {"udp": {"src_port": {"increment": [1000, 1063]},
                                            "dst_port": 9}}]}]})";
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        NS_TEST_EXPECT_MSG_EQ(scenario.GetStreams()[0].name, "stream1", "the default name");
        scenario.SetOutputDir(CreateTempDirFilename("streams-reorder"));
        scenario.Build();
        scenario.Run();

        const auto& result = scenario.GetStreamResults()[0];
        NS_TEST_EXPECT_MSG_EQ(result.rxPackets, 200, "all arrive");
        NS_TEST_EXPECT_MSG_GT(result.reordered, 0, "some overtake others");
        NS_TEST_EXPECT_MSG_GT(result.delayMax - result.delayMin,
                              90000,
                              "the paths differ by 99 us");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * basic_tunnel.p4 acts on the headers that its parser reads, and only on those
 */
class P4StreamParserTestCase : public TestCase
{
  public:
    P4StreamParserTestCase()
        : TestCase("Streams and a parser: a header the parser reads, and one it does not")
    {
    }

  private:
    void DoRun() override
    {
        bool queues = P4Scenario::HasQueueTraces();
        // myTunnel (proto_id, dst_id) after EtherType 0xDC, as basic_tunnel.p4 parses it,
        // or after 0x88b5, which its parser does not know
        const std::string tunnel = R"({"custom": {"fields": [
            {"name": "proto_id", "bits": 16, "value": "0x0800"},
            {"name": "dst_id", "bits": 16, "value": 2}]}})";
        std::string json = R"({"version": 0, "name": "parser", "stop": "3s",
          "switches": [{"name": "s1",
                        "program": "p4sim:examples/p4src/basic_tunnel/basic_tunnel.json",
                        "flow_table": "basic-tunnel/s1.txt"}],
          "hosts": ["h1", "h2", "h3"],
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"},
                    {"from": "h3", "to": "s1"}],
          "streams": [
            {"name": "tunnel", "from": "h1", "to": "h2", "interval": "1ms", "packets": 20,
             "start": "1s", "headers": [{"ethernet": {"type": "0xdc"}}, TUNNEL,
                                        {"ipv4": {"dst": "10.0.0.3"}}]},
            {"name": "unknown-type", "from": "h1", "to": "h2", "interval": "1ms",
             "packets": 20, "start": "1s",
             "headers": [{"ethernet": {"type": "0x88b5"}}, TUNNEL]},
            {"name": "plain-ipv4", "from": "h1", "to": "h3", "interval": "1ms", "packets": 20,
             "start": "1s", "headers": ["ethernet", "ipv4", {"udp": {"dst_port": 9}}]}],
          "output": {"queues": QUEUES}})";
        json = Replace(Replace(Replace(json, "TUNNEL", tunnel), "TUNNEL", tunnel),
                       "QUEUES",
                       queues ? "true" : "false");
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR + "/examples/scenarios");
        std::string dir = CreateTempDirFilename("streams-parser");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();

        const auto& results = scenario.GetStreamResults();
        NS_TEST_ASSERT_MSG_EQ(results.size(), 3, "three streams");
        NS_TEST_EXPECT_MSG_EQ(results[0].rxPackets, 20, "tunnel: to h2 by dst_id, not to h3");
        NS_TEST_EXPECT_MSG_EQ(results[1].txPackets, 20, "unknown-type: sent");
        NS_TEST_EXPECT_MSG_EQ(results[1].rxPackets, 0, "unknown-type: the parser skips it");
        NS_TEST_EXPECT_MSG_EQ(results[2].rxPackets, 20, "plain-ipv4: to h3 by its address");
        NS_TEST_EXPECT_MSG_EQ(ReadCsv(dir + "/flows.csv").size(), 1, "flows.csv: no flows");
        if (queues)
        {
            // Port 0 (back to h1): unknown-type; port 1 (h2): tunnel; port 2 (h3): plain-ipv4
            auto rows = ReadCsv(dir + "/queues.csv");
            std::map<std::string, uint32_t> enqueued;
            for (size_t i = 1; i < rows.size(); i++)
            {
                if (rows[i][Column(rows, "event")] == "enqueue")
                {
                    enqueued[rows[i][Column(rows, "port")]]++;
                }
            }
            NS_TEST_EXPECT_MSG_EQ(enqueued["0"], 20, "port 0: the frames the parser skips");
            NS_TEST_EXPECT_MSG_EQ(enqueued["1"], 20, "port 1: tunnel");
            NS_TEST_EXPECT_MSG_EQ(enqueued["2"], 20, "port 2: plain-ipv4");
        }
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The checks of key expect: which hold, and what the others report
 */
class P4ScenarioExpectTestCase : public TestCase
{
  public:
    P4ScenarioExpectTestCase()
        : TestCase(
              "expect: the number of rows and the values of their columns, checked after Run()")
    {
    }

  private:
    void DoRun() override
    {
        // h1 sends three echo requests to h2: two flows, request and reply, of three packets
        std::string json = Replace(Replace(MINIMAL,
                                           R"("program": "p4sim:examples/p4src/hello/hello.json")",
                                           R"("program": "p4sim:examples/p4src/hello/hello.json",
                       "flow_table": "p4sim:examples/p4src/hello/flowtable.txt")"),
                                   R"("hosts")",
                                   R"("applications": [
                 {"type": "udp-echo-server", "host": "h2", "port": 9},
                 {"type": "udp-echo-client", "host": "h1", "to": "h2", "port": 9, "packets": 3,
                  "interval": "100ms", "start": "100ms"}],
               "expect": [
                 {"in": "apps", "where": {"type": "udp-echo-client"}, "rx_packets": 3},
                 {"in": "flows", "rows": 2, "lost_packets": 0, "delay_mean_ns": {"max": 1000000}},
                 {"in": "apps", "where": {"host": "h1", "port": 9}, "to": "h2"},
                 {"in": "apps", "where": {"type": "udp-echo-client"}, "rx_packets": {"min": 4}},
                 {"in": "flows", "rows": {"min": 3, "max": 5}},
                 {"in": "flows", "where": {"src_host": "h9"}, "lost_packets": 0},
                 {"in": "apps", "tx_packets": 3},
                 {"in": "flows", "delay_mean_ns": {"max": 1}, "rows": {"max": 1}}],
               "hosts")");
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        scenario.SetOutputDir(CreateTempDirFilename("expect"));
        scenario.Build();
        scenario.Run();

        const auto& results = scenario.GetExpectResults();
        NS_TEST_ASSERT_MSG_EQ(results.size(), 8, "one outcome per check");
        auto expect =
            [&results,
             this](uint32_t i, bool holds, const std::string& what, const std::string& reason) {
                NS_TEST_EXPECT_MSG_EQ(results[i].holds,
                                      holds,
                                      "expect[" << i << "]: " << results[i].reason);
                NS_TEST_EXPECT_MSG_EQ(results[i].what, what, "expect[" << i << "]");
                NS_TEST_EXPECT_MSG_NE(results[i].reason.find(reason),
                                      std::string::npos,
                                      "expect[" << i << "]: expected \"" << reason << "\", got \""
                                                << results[i].reason << "\"");
            };
        expect(0, true, "expect[0] apps.csv where type = udp-echo-client", "");
        expect(1, true, "expect[1] flows.csv", "");
        expect(2, true, "expect[2] apps.csv where host = h1, port = 9", "");
        expect(3,
               false,
               "expect[3] apps.csv where type = udp-echo-client",
               "rx_packets is 3, expected at least 4");
        expect(4, false, "expect[4] flows.csv", "2 rows, expected between 3 and 5");
        expect(5, false, "expect[5] flows.csv where src_host = h9", "no such rows");
        // A server does not count what it sends: its cell is empty
        expect(6, false, "expect[6] apps.csv", "tx_packets is empty in app 0, expected 3");
        // Both checks fail: the reasons of both, the rows by their first column
        expect(7, false, "expect[7] flows.csv", "2 rows, expected at most 1; delay_mean_ns is ");
        NS_TEST_EXPECT_MSG_NE(
            results[7].reason.find(" in flow 1 and 1 more row, expected at most 1"),
            std::string::npos,
            results[7].reason);
    }
};

/**
 * \ingroup p4sim-tools-tests
 * Workloads: the flows that Build() makes for each pattern, their ideal times,
 * and what Run() reports of them
 */
class P4ScenarioWorkloadTestCase : public TestCase
{
  public:
    P4ScenarioWorkloadTestCase()
        : TestCase("workloads: flows by pattern, ideal times, fct.csv and checks over the rows")
    {
    }

  private:
    void DoRun() override
    {
        // Flows of one segment and of two, and an incast of 100 kB flows to h3
        const std::string json = Replace(STAR, R"("topology")", R"("tcp": {"segment_size": 1448},
            "workloads": [
              {"name": "one", "size": 1448, "load": 0.01, "flows": 6},
              {"name": "two", "size": 2896, "load": 0.01, "flows": 6, "pattern": "permutation"},
              {"name": "in", "size": 100000, "load": 0.2, "flows": 8, "pattern": "incast",
               "to": "h3", "start": "10ms", "stop": "60ms"}],
            "expect": [
              {"in": "fct", "rows": 20, "slowdown": {"min": 1}},
              {"in": "fct", "where": {"workload": "in"},
               "size_bytes": {"sum": 800000, "mean": 100000, "median": 100000,
                              "p99": {"min": 100000, "max": 100000}}},
              {"in": "fct", "where": {"size_bytes": {"max": 2896}}, "rows": 12},
              {"in": "fct", "where": {"workload": "one"}, "fct_ns": {"mean": {"max": 1}}}],
            "topology")");
        auto segmentSize = []() {
            TypeId::AttributeInformation info;
            TcpSocket::GetTypeId().LookupAttributeByName("SegmentSize", &info);
            return DynamicCast<const UintegerValue>(info.initialValue)->Get();
        };
        const uint32_t before = segmentSize();
        P4Scenario scenario;
        scenario.LoadString(json, TOOLS_DIR);
        scenario.SetOutputDir(CreateTempDirFilename("workloads"));
        scenario.Build();
        NS_TEST_EXPECT_MSG_EQ(segmentSize(), 1448, "tcp.segment_size: the default for the run");

        const auto& flows = scenario.GetWorkloadFlows();
        NS_TEST_ASSERT_MSG_EQ(flows.size(), 20, "the flows that key flows allows");
        const std::vector<uint64_t> sizes{1448, 2896, 100000};
        std::map<uint32_t, uint32_t> count;
        std::map<uint32_t, uint32_t> receiverOf;
        std::map<int64_t, std::set<uint32_t>> incast;
        for (uint32_t i = 0; i < flows.size(); i++)
        {
            const auto& flow = flows[i];
            count[flow.workload]++;
            NS_TEST_EXPECT_MSG_EQ(flow.size, sizes[flow.workload], "flow " << i << ": its size");
            NS_TEST_EXPECT_MSG_NE(flow.from, flow.to, "flow " << i << ": not to itself");
            if (i > 0)
            {
                NS_TEST_EXPECT_MSG_GT_OR_EQ(flow.start, flows[i - 1].start, "in order of start");
            }
            if (flow.workload == 1)
            {
                auto [known, added] = receiverOf.emplace(flow.from, flow.to);
                NS_TEST_EXPECT_MSG_EQ(known->second, flow.to, "permutation: one receiver each");
            }
            if (flow.workload == 2)
            {
                NS_TEST_EXPECT_MSG_EQ(flow.to, 2, "incast: all flows to h3");
                NS_TEST_EXPECT_MSG_GT_OR_EQ(flow.start, MilliSeconds(10), "incast: from start");
                NS_TEST_EXPECT_MSG_LT(flow.start, MilliSeconds(60), "incast: before stop");
                incast[flow.start.GetNanoSeconds()].insert(flow.from);
            }
        }
        NS_TEST_EXPECT_MSG_EQ(count[0], 6, "flows of workload one");
        NS_TEST_EXPECT_MSG_EQ(count[1], 6, "flows of workload two");
        NS_TEST_EXPECT_MSG_EQ(count[2], 8, "flows of workload in");
        std::set<uint32_t> receivers;
        for (const auto& [from, to] : receiverOf)
        {
            receivers.insert(to);
        }
        NS_TEST_EXPECT_MSG_EQ(receivers.size(), receiverOf.size(), "permutation: one sender each");
        NS_TEST_EXPECT_MSG_EQ(incast.size(), 4, "incast: four times, h1 and h2 at once");
        for (const auto& [start, from] : incast)
        {
            NS_TEST_EXPECT_MSG_EQ(from.size(), 2, "incast at " << start << " ns: h1 and h2");
        }

        // Alone, a flow takes the handshake and its data on a path of two links of
        // 1 us and the switch: three times one way, its first packet over both
        // links, and each further packet at 10 Gb/s; a packet has 66 bytes of
        // TCP (with timestamps), IPv4 and Ethernet around its data
        TimeValue pipeline;
        int64_t switchNs =
            scenario.GetSwitches()[0].device->GetAttributeFailSafe("PipelineDelay", pipeline)
                ? pipeline.Get().GetNanoSeconds()
                : 0;
        auto wireNs = [](uint64_t data) { return (data + 66) * 8 / 10.0; };
        for (const auto& flow : flows)
        {
            uint64_t first = std::min<uint64_t>(flow.size, 1448);
            uint64_t rest = flow.size - first;
            double ns = 3 * (2000 + switchNs) + 2 * wireNs(first) + (rest / 1448) * wireNs(1448) +
                        (rest % 1448 ? wireNs(rest % 1448) : 0);
            NS_TEST_EXPECT_MSG_EQ(flow.idealNs,
                                  std::llround(ns),
                                  "the ideal time of " << flow.size << " bytes");
        }
        auto oneSegment = std::find_if(flows.begin(), flows.end(), [](const auto& flow) {
            return flow.workload == 0;
        });
        NS_TEST_EXPECT_MSG_EQ(oneSegment->idealNs,
                              std::llround(6000 + 3 * switchNs + 2 * 1211.2),
                              "one segment: 1514 bytes at 10 Gb/s, 1211.2 ns on each link");

        scenario.Run();
        NS_TEST_EXPECT_MSG_EQ(segmentSize(), before, "the default as before, after Run()");
        const auto& results = scenario.GetWorkloadFlowResults();
        NS_TEST_ASSERT_MSG_EQ(results.size(), flows.size(), "a result for each flow");
        double fastest = 1e9;
        for (uint32_t i = 0; i < flows.size(); i++)
        {
            NS_TEST_EXPECT_MSG_EQ(results[i].rxBytes, flows[i].size, "flow " << i << ": all bytes");
            int64_t fct = results[i].endNs - flows[i].start.GetNanoSeconds();
            NS_TEST_EXPECT_MSG_GT_OR_EQ(fct, flows[i].idealNs, "flow " << i << ": not below ideal");
            if (flows[i].workload == 0)
            {
                fastest = std::min(fastest, double(fct) / flows[i].idealNs);
            }
        }
        // The frames of the handshake take time on the links too, not in the ideal
        NS_TEST_EXPECT_MSG_LT(fastest, 1.1, "a flow of one segment alone: close to its ideal");

        auto rows = ReadCsv(scenario.GetOutputDir() + "/fct.csv");
        NS_TEST_ASSERT_MSG_EQ(rows.size(), 21, "fct.csv: a header and a row for each flow");
        std::ostringstream header;
        for (uint32_t c = 0; c < rows[0].size(); c++)
        {
            header << (c ? "," : "") << rows[0][c];
        }
        NS_TEST_EXPECT_MSG_EQ(header.str(),
                              "flow,workload,from,to,size_bytes,start_ns,end_ns,fct_ns,ideal_ns,"
                              "slowdown,rx_bytes",
                              "the columns of fct.csv");
        const auto& last = rows[20];
        NS_TEST_EXPECT_MSG_EQ(last[Column(rows, "flow")], "19", "flow");
        NS_TEST_EXPECT_MSG_EQ(last[Column(rows, "workload")],
                              (std::vector<std::string>{"one", "two", "in"})[flows[19].workload],
                              "workload");
        NS_TEST_EXPECT_MSG_EQ(last[Column(rows, "to")],
                              scenario.GetHosts()[flows[19].to].name,
                              "to");
        int64_t fct = results[19].endNs - flows[19].start.GetNanoSeconds();
        NS_TEST_EXPECT_MSG_EQ(last[Column(rows, "fct_ns")], std::to_string(fct), "fct_ns");
        std::ostringstream slowdown;
        slowdown << std::fixed << std::setprecision(3) << double(fct) / flows[19].idealNs;
        NS_TEST_EXPECT_MSG_EQ(last[Column(rows, "slowdown")], slowdown.str(), "slowdown");

        // Checks over the rows: sum, mean, median and percentiles, and where with a range
        const auto& checks = scenario.GetExpectResults();
        NS_TEST_ASSERT_MSG_EQ(checks.size(), 4, "one outcome per check");
        NS_TEST_EXPECT_MSG_EQ(checks[0].holds, true, checks[0].reason);
        NS_TEST_EXPECT_MSG_EQ(checks[1].holds, true, checks[1].reason);
        NS_TEST_EXPECT_MSG_EQ(checks[2].holds, true, checks[2].reason);
        NS_TEST_EXPECT_MSG_EQ(checks[2].what,
                              "expect[2] fct.csv where size_bytes at most 2896",
                              "a range in where");
        NS_TEST_EXPECT_MSG_EQ(checks[3].holds, false, "the mean is above 1 ns");
        NS_TEST_EXPECT_MSG_NE(checks[3].reason.find("fct_ns mean is "),
                              std::string::npos,
                              checks[3].reason);
        NS_TEST_EXPECT_MSG_NE(checks[3].reason.find(" over 6 rows, expected at most 1"),
                              std::string::npos,
                              checks[3].reason);

        // The same scenario again in this program: the same flows
        P4Scenario again;
        again.LoadString(json, TOOLS_DIR);
        again.SetOutputDir(CreateTempDirFilename("workloads-again"));
        again.Build();
        const auto& flowsAgain = again.GetWorkloadFlows();
        NS_TEST_ASSERT_MSG_EQ(flowsAgain.size(), flows.size(), "the same number of flows");
        for (uint32_t i = 0; i < flows.size(); i++)
        {
            NS_TEST_EXPECT_MSG_EQ(flowsAgain[i].from, flows[i].from, "flow " << i);
            NS_TEST_EXPECT_MSG_EQ(flowsAgain[i].to, flows[i].to, "flow " << i);
            NS_TEST_EXPECT_MSG_EQ(flowsAgain[i].start, flows[i].start, "flow " << i);
        }
        // Without Run(), its events and nodes stay: away with them
        Simulator::Destroy();
    }
};

/**
 * \ingroup p4sim-tools-tests
 * Key ecn: the program of routing marks ECN-capable packets in a full queue
 */
class P4ScenarioEcnTestCase : public TestCase
{
  public:
    P4ScenarioEcnTestCase()
        : TestCase("ecn: ipv4-router marks ECT packets with CE from the threshold on")
    {
    }

  private:
    /// Counts the packets with CE that arrive at a host
    static void CountCe(uint32_t* count, const Ipv4Header& header, Ptr<const Packet>, uint32_t)
    {
        if (header.GetEcn() == Ipv4Header::ECN_CE)
        {
            (*count)++;
        }
    }

    /// \return the packets with CE at h3, the receiver of an incast of h1 and h2.
    /// With marks the queue stays short, and every flow finishes. Without, the
    /// queue overflows, and a flow may wait for a timeout of 1 s (ns-3.39)
    uint32_t MarkedPackets(const std::string& keys, bool marks)
    {
        P4Scenario scenario;
        scenario.LoadString(Replace(STAR, R"("topology")", keys + R"(, "workloads": [
                {"size": 300000, "load": 0.5, "flows": 2, "pattern": "incast", "to": "h3"}],
                "topology")"),
                            TOOLS_DIR);
        scenario.SetOutputDir(CreateTempDirFilename("ecn"));
        scenario.Build();
        uint32_t count = 0;
        scenario.GetHosts()[2].node->GetObject<Ipv4L3Protocol>()->TraceConnectWithoutContext(
            "LocalDeliver",
            MakeBoundCallback(&CountCe, &count));
        scenario.Run();
        for (const auto& result : scenario.GetWorkloadFlowResults())
        {
            if (marks)
            {
                NS_TEST_EXPECT_MSG_GT_OR_EQ(result.endNs, 0, keys << ": every flow finishes");
            }
        }
        return count;
    }

    void DoRun() override
    {
        NS_TEST_EXPECT_MSG_GT(MarkedPackets(R"("tcp": {"congestion": "dctcp"},
                                               "ecn": {"threshold": 5})",
                                            true),
                              0,
                              "DCTCP sends ECT: marked from 5 packets in the queue on");
        NS_TEST_EXPECT_MSG_GT(MarkedPackets(R"("tcp": {"congestion": "newreno", "ecn": true},
                                               "ecn": {"threshold": 5})",
                                            true),
                              0,
                              "classic ECN sends ECT too");
        NS_TEST_EXPECT_MSG_EQ(MarkedPackets(R"("tcp": {"congestion": "dctcp"})", false),
                              0,
                              "no threshold: no marks");
        NS_TEST_EXPECT_MSG_EQ(MarkedPackets(R"("tcp": {"congestion": "newreno"},
                                               "ecn": {"threshold": 5})",
                                            false),
                              0,
                              "TCP without ECN: its packets are not ECT, not marked");
    }
};

/**
 * \ingroup p4sim-tools-tests
 * Keys output.queue_depth, output.counters and output.registers: samples of the
 * ports, counters and registers of the switches at fixed times
 */
class P4ScenarioSamplesTestCase : public TestCase
{
  public:
    P4ScenarioSamplesTestCase()
        : TestCase("Samples: the packets at the ports, counters and registers, every interval")
    {
    }

  private:
    /// \return the rows of \p file of \p dir, without the header
    static std::vector<std::vector<std::string>> Rows(const std::string& dir,
                                                      const std::string& file)
    {
        auto rows = ReadCsv(dir + "/" + file);
        if (!rows.empty())
        {
            rows.erase(rows.begin());
        }
        return rows;
    }

    /// The incast of the ECN test, with samples of the router's queues and counter
    void Router()
    {
        const bool queues = P4Scenario::HasQueueTraces();
        std::string output = R"("output": {"counters": {"every": "1ms",
                                    "names": [{"name": "port_tx", "index": {"max": 2}}]})";
        output += queues ? R"(, "queue_depth": {"every": "1ms"}})" : "}";
        P4Scenario scenario;
        scenario.LoadString(Replace(STAR, R"("topology")", output + R"(,
                "tcp": {"congestion": "dctcp"}, "ecn": {"threshold": 5},
                "workloads": [{"size": 300000, "load": 0.5, "flows": 2, "pattern": "incast",
                               "to": "h3"}],
                "topology")"),
                            TOOLS_DIR);
        const std::string dir = CreateTempDirFilename("samples");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();
        // h3 is on port 2 of s1; samples at 1 ms to 99 ms
        uint32_t h3 = 2;
        NS_TEST_ASSERT_MSG_EQ(scenario.GetSwitches()[0].ports, 3, "s1 has three ports");

        auto counters = Rows(dir, "counters.csv");
        NS_TEST_ASSERT_MSG_EQ(counters.size(), 99 * 3, "counters.csv: 99 samples of 3 indexes");
        NS_TEST_EXPECT_MSG_EQ(counters[0][0], "1000000", "the first sample at 1 ms");
        NS_TEST_EXPECT_MSG_EQ(counters.back()[0], "99000000", "the last at 99 ms");
        std::vector<uint64_t> packets(3);
        std::vector<uint64_t> bytes(3);
        for (const auto& row : counters)
        {
            NS_TEST_ASSERT_MSG_EQ(row.size(), 6, "time, switch, counter, index, packets, bytes");
            NS_TEST_EXPECT_MSG_EQ(row[1] + " " + row[2], "s1 RouterEgress.port_tx", "its name");
            uint32_t index = std::stoul(row[3]);
            uint64_t p = std::stoull(row[4]);
            uint64_t b = std::stoull(row[5]);
            NS_TEST_EXPECT_MSG_GT_OR_EQ(p, packets.at(index), "a counter only grows");
            NS_TEST_EXPECT_MSG_GT_OR_EQ(b, bytes.at(index), "its bytes too");
            packets[index] = p;
            bytes[index] = b;
        }
        // The data of both flows left on the port of h3, with their headers
        uint64_t data = 0;
        for (const auto& result : scenario.GetWorkloadFlowResults())
        {
            NS_TEST_EXPECT_MSG_GT_OR_EQ(result.endNs, 0, "every flow finishes");
            data += result.rxBytes;
        }
        NS_TEST_EXPECT_MSG_EQ(data, 600000, "the flows brought 600000 bytes");
        NS_TEST_EXPECT_MSG_GT(bytes[h3], data, "port 2 sent them, with their headers");
        NS_TEST_EXPECT_MSG_LT(bytes[0] + bytes[1], bytes[h3] / 10, "ACKs left on ports 0, 1");

        if (!queues)
        {
            return;
        }
        auto depth = Rows(dir, "queue_depth.csv");
        NS_TEST_ASSERT_MSG_EQ(depth.size(), 99 * 3, "queue_depth.csv: 99 samples of 3 ports");
        uint32_t most[3] = {0, 0, 0};
        uint64_t mostBytes[3] = {0, 0, 0};
        for (const auto& row : depth)
        {
            NS_TEST_ASSERT_MSG_EQ(row.size(),
                                  7,
                                  "time, switch, port, packets, bytes, max_packets, max_bytes");
            uint32_t port = std::stoul(row[2]);
            uint32_t now = std::stoul(row[3]);
            uint64_t nowBytes = std::stoull(row[4]);
            uint32_t max = std::stoul(row[5]);
            uint64_t maxBytes = std::stoull(row[6]);
            NS_TEST_EXPECT_MSG_LT_OR_EQ(now, max, "the packets now are among the most");
            NS_TEST_EXPECT_MSG_LT_OR_EQ(nowBytes, maxBytes, "their bytes too");
            NS_TEST_EXPECT_MSG_EQ((now == 0), (nowBytes == 0), "no packets, no bytes");
            // Frames of at most 1514 bytes, and of 54 at least (an ACK)
            NS_TEST_EXPECT_MSG_LT_OR_EQ(nowBytes, now * 1514ULL, "bytes of the packets");
            NS_TEST_EXPECT_MSG_GT_OR_EQ(nowBytes, now * 54ULL, "bytes of the packets");
            most[port] = std::max(most[port], max);
            mostBytes[port] = std::max(mostBytes[port], maxBytes);
        }
        NS_TEST_EXPECT_MSG_GT_OR_EQ(most[h3], 5, "the incast queued at the port of h3");
        NS_TEST_EXPECT_MSG_GT_OR_EQ(mostBytes[h3], 5 * 1000ULL, "with full segments");
        NS_TEST_EXPECT_MSG_LT_OR_EQ(most[0] + most[1], 4, "the ACKs did not queue");
        NS_TEST_EXPECT_MSG_EQ(depth.back()[3] + " " + depth.back()[4],
                              "0 0",
                              "the queue is empty at the end");
    }

    /// P4sim's queueing.p4 counts the packets of each queue in a register
    void Registers()
    {
        P4Scenario scenario;
        scenario.LoadString(R"({
          "version": 0, "name": "t", "stop": "50ms",
          "switches": [{"name": "s1", "program": "p4sim:examples/p4src/queueing/queueing.json",
                        "flow_table": "p4sim:examples/p4src/queueing/flowtable_0.txt"}],
          "hosts": [{"name": "h1", "ip": "10.1.1.1/24"}, {"name": "h2", "ip": "10.1.1.2/24"}],
          "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"}],
          "applications": [
            {"type": "udp-echo-server", "host": "h2", "port": 9},
            {"type": "udp-echo-client", "host": "h1", "to": "h2", "port": 9, "packets": 3,
             "interval": "1ms", "start": "12ms"}],
          "output": {"registers": {"every": "10ms",
                                   "names": [{"name": "packets", "index": 0}, "max_qdepth"]}}
        })",
                            TOOLS_DIR);
        const std::string dir = CreateTempDirFilename("registers");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();
        auto rows = Rows(dir, "registers.csv");
        // At 10, 20, 30 and 40 ms: packets[0] and max_qdepth[0..7]
        NS_TEST_ASSERT_MSG_EQ(rows.size(), 4 * 9, "registers.csv: 4 samples of 9 indexes");
        std::vector<std::string> packets;
        for (const auto& row : rows)
        {
            NS_TEST_ASSERT_MSG_EQ(row.size(), 5, "time, switch, register, index, value");
            if (row[2] == "MyEgress.packets")
            {
                NS_TEST_EXPECT_MSG_EQ(row[3], "0", "only index 0 of packets");
                packets.push_back(row[0] + ":" + row[4]);
            }
            else
            {
                NS_TEST_EXPECT_MSG_EQ(row[2], "MyEgress.max_qdepth", "the other register");
            }
        }
        // Three requests and their replies left through queue 0 between 12 and 15 ms
        NS_TEST_EXPECT_MSG_EQ(Join(packets),
                              "10000000:0 20000000:6 30000000:6 40000000:6",
                              "packets[0] at each sample");
    }

    /// \return the texts joined by spaces
    static std::string Join(const std::vector<std::string>& texts)
    {
        std::string joined;
        for (const auto& text : texts)
        {
            joined += (joined.empty() ? "" : " ") + text;
        }
        return joined;
    }

    void DoRun() override
    {
        Router();
        Registers();
    }
};

/**
 * \ingroup p4sim-tools-tests
 * Key int: the switches of routing add their metadata to the packets of watched
 * UDP flows, the sinks report to the collector, and the hosts get the packets as
 * they were sent
 */
class P4ScenarioIntTestCase : public TestCase
{
  public:
    P4ScenarioIntTestCase()
        : TestCase("INT: the switches on the path of a watched flow report to the collector")
    {
    }

  private:
    /// \return the rows of \p file of \p dir, without the header
    static std::vector<std::vector<std::string>> Rows(const std::string& dir,
                                                      const std::string& file)
    {
        auto rows = ReadCsv(dir + "/" + file);
        if (!rows.empty())
        {
            rows.erase(rows.begin());
        }
        return rows;
    }

    /**
     * Leaf-spine with single-path routing: h1 to h3 over spine2 and h1 to h2 on
     * leaf1, both watched, and h2 to h3, not watched; the collector is h4
     * \param maxHops int.max_hops
     * \return the rows of int.csv, after checking that the servers got every packet
     */
    std::vector<std::vector<std::string>> Run(uint32_t maxHops)
    {
        P4Scenario scenario;
        scenario.LoadString(R"({"version": 0, "name": "int", "stop": "50ms",
          "topology": {"type": "leaf-spine", "spines": 2, "leaves": 2, "hosts_per_leaf": 2},
          "routing": "single-path",
          "applications": [
            {"type": "udp-server", "host": "h3", "port": 5000},
            {"type": "udp-server", "host": "h2", "port": 7000},
            {"type": "udp-server", "host": "h3", "port": 6000},
            {"type": "udp-client", "host": "h1", "to": "h3", "port": 5000, "packets": 10,
             "interval": "1ms", "size": 200},
            {"type": "udp-client", "host": "h1", "to": "h2", "port": 7000, "packets": 5,
             "interval": "1ms", "size": 200},
            {"type": "udp-client", "host": "h2", "to": "h3", "port": 6000, "packets": 5,
             "interval": "1ms", "size": 200}],
          "int": {"collector": "h4", "max_hops": )" +
                                std::to_string(maxHops) + R"(,
                  "flows": [{"from": "h1", "to": "h3", "port": 5000},
                            {"from": "h1", "to": "h2", "port": 7000}]}
        })",
                            TOOLS_DIR);
        const std::string dir = CreateTempDirFilename("int");
        scenario.SetOutputDir(dir);
        scenario.Build();
        scenario.Run();

        // The servers got every packet; the hosts sent and received the same bytes
        for (const auto& row : Rows(dir, "apps.csv"))
        {
            if (row[1] == "udp-server")
            {
                NS_TEST_EXPECT_MSG_EQ(row[9] + " lost " + row[11],
                                      (row[4] == "5000" ? "10" : "5") + std::string(" lost 0"),
                                      "the server on port " << row[4]);
            }
        }
        auto flows = Rows(dir, "flows.csv");
        NS_TEST_EXPECT_MSG_EQ(flows.size(), 3, "flows.csv: the three flows, not the reports");
        for (const auto& row : flows)
        {
            NS_TEST_EXPECT_MSG_EQ(row[10], row[8], "the INT headers left the packets");
            NS_TEST_EXPECT_MSG_NE(row[2], "h4", "no flow to the collector");
        }
        return Rows(dir, "int.csv");
    }

    void DoRun() override
    {
        // Each hop: number, switch, ingress and egress port, and whether it has a latency
        std::map<std::string, std::vector<std::string>> hops; // by flow
        std::set<std::string> reports;
        auto rows = Run(8);
        for (const auto& row : rows)
        {
            NS_TEST_ASSERT_MSG_EQ(row.size(), 12, "the columns of int.csv");
            reports.insert(row[1]);
            hops[row[2] + " " + row[3] + ">" + row[4]].push_back(
                row[5] + " " + row[6] + " " + row[7] + ">" + row[8] + (row[9].empty() ? "" : " t") +
                (row[10].empty() ? "" : " q") + (row[11].empty() ? "" : " n"));
        }
        NS_TEST_EXPECT_MSG_EQ(reports.size(), 15, "a report for each packet of the flows");
        NS_TEST_EXPECT_MSG_EQ(rows.size(), 10 * 3 + 5, "three hops to h3, one to h2");
        std::string over = "0 leaf1 0>3 t q n|1 spine2 0>1 t q n|2 leaf2 3>0|";
        std::string expected;
        for (uint32_t i = 0; i < 10; i++)
        {
            expected += over;
        }
        std::string joined;
        for (const auto& hop : hops["0 h1>h3"])
        {
            joined += hop + "|";
        }
        NS_TEST_EXPECT_MSG_EQ(joined, expected, "h1 to h3: leaf1, spine2, then the sink leaf2");
        joined.clear();
        for (const auto& hop : hops["1 h1>h2"])
        {
            joined += hop + "|";
        }
        NS_TEST_EXPECT_MSG_EQ(joined,
                              "0 leaf1 0>1|0 leaf1 0>1|0 leaf1 0>1|0 leaf1 0>1|0 leaf1 0>1|",
                              "h1 to h2: leaf1 is source and sink");
        NS_TEST_EXPECT_MSG_EQ(hops.size(), 2, "no reports of the flow that is not watched");

        // Two hops at most: leaf2 finds none left and adds nothing
        rows = Run(2);
        NS_TEST_EXPECT_MSG_EQ(rows.size(), 10 * 2 + 5, "two hops to h3, one to h2");
        for (const auto& row : rows)
        {
            if (row[3] + ">" + row[4] == "h1>h3")
            {
                NS_TEST_EXPECT_MSG_EQ(row[6] + " " + std::to_string(row[9].empty()),
                                      (row[5] == "0" ? "leaf1" : "spine2") + std::string(" 0"),
                                      "hop " << row[5] << ", with its latency");
            }
        }
    }
};

/**
 * \ingroup p4sim-tools-tests
 * The tests of p4sim-tools
 */
class P4simToolsTestSuite : public TestSuite
{
  public:
    P4simToolsTestSuite()
        : TestSuite("p4sim-tools", TestSuite::Type::UNIT)
    {
        AddTestCase(new P4ScenarioMistakesTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioDefaultsTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioHelloTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioRoutersTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioBottleneckTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioTopologyTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioRoutesTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioLeafSpineTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioPathsTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4StreamFramesTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4StreamSwitchTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4StreamVxlanTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4StreamReorderTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4StreamParserTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioExpectTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4FlowSizeCdfTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioWorkloadTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioEcnTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioSamplesTestCase, P4SIM_TOOLS_QUICK);
        AddTestCase(new P4ScenarioIntTestCase, P4SIM_TOOLS_QUICK);
    }
};

/// The test suite
static P4simToolsTestSuite g_p4simToolsTestSuite;
