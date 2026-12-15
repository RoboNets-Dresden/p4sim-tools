/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#include "ns3/p4-scenario.h"
#include "ns3/test.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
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
const std::string TOOLS_DIR = P4SIM_TOOLS_DIR;

/// The smallest scenario: two hosts on a switch with hello.p4
const std::string MINIMAL = R"({
  "version": 0,
  "name": "t",
  "stop": "1s",
  "switches": [{"name": "s1", "program": "p4sim:examples/p4src/hello/hello.json"}],
  "hosts": ["h1", "h2"],
  "links": [{"from": "h1", "to": "s1"}, {"from": "h2", "to": "s1"}]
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
    }
};

/// The test suite
static P4simToolsTestSuite g_p4simToolsTestSuite;
