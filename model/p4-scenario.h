/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4_SCENARIO_H
#define P4_SCENARIO_H

#include "ns3/application.h"
#include "ns3/nstime.h"
#include "ns3/ptr.h"

#include <cstdint>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace Json
{
class Value;
}

namespace ns3
{

class Node;
class P4SwitchNetDevice;
class SwitchedEthernetHostDevice;
class P4ScenarioFlowLog;
class P4ScenarioQueueLog;

/**
 * \ingroup p4sim-tools
 * A mistake in a scenario: the message names the place in the file, such as
 * "links[2].to", and what is wrong there.
 */
class P4ScenarioError : public std::runtime_error
{
  public:
    using std::runtime_error::runtime_error;
};

/**
 * \ingroup p4sim-tools
 * A P4sim experiment that a scenario file describes (doc/scenario.md): P4
 * switches with their programs and flow tables, hosts, the links between them,
 * applications on the hosts, and the results to write. The runner
 * p4sim-scenario reads the file as JSON; python/p4sim_scenario.py converts YAML.
 *
 * \code
 * P4Scenario scenario;
 * scenario.Load("hello.json"); // reads and checks the file
 * scenario.Build();            // creates the network
 * scenario.Run();              // runs it, writes the results, destroys the simulator
 * \endcode
 *
 * Load() checks what can be checked before the simulation (keys, names, times,
 * rates, addresses, ports, the attributes of the switches) and throws a
 * P4ScenarioError for the first mistake. Build() and Run() stop only where
 * P4sim itself stops, for example on a P4 program that does not load.
 */
class P4Scenario
{
  public:
    /// A P4 switch
    struct Switch
    {
        std::string name;      ///< its name
        uint32_t arch{0};      ///< P4SwitchNetDevice's P4SwitchArch
        std::string program;   ///< the compiled P4 program (JsonPath)
        std::string flowTable; ///< its flow table (FlowTablePath); empty for none
        /// further attributes of P4SwitchNetDevice, as text
        std::vector<std::pair<std::string, std::string>> attributes;
        uint32_t ports{0};             ///< its ports, after Load()
        std::string routerMac;         ///< its MAC address in the routes; empty without routing
        std::string routes;            ///< the flow table that routing made; empty without it
        Ptr<Node> node;                ///< its node, after Build()
        Ptr<P4SwitchNetDevice> device; ///< its device, after Build()
    };

    /// A host, with one link to a switch
    struct Host
    {
        std::string name;                       ///< its name
        std::string ip;                         ///< its IPv4 address
        uint32_t prefix{24};                    ///< the length of its network prefix
        std::string mac;                        ///< its MAC address
        std::string gateway;                    ///< its default gateway; empty for none
        std::string gatewayMac;                 ///< the MAC address of the gateway (static ARP)
        uint32_t link{0};                       ///< its link, after Load()
        Ptr<Node> node;                         ///< its node, after Build()
        Ptr<SwitchedEthernetHostDevice> device; ///< its device, after Build()
    };

    /// A link between a host and a switch, or between two switches
    struct Link
    {
        std::string from;     ///< one end
        std::string to;       ///< the other end
        int64_t fromPort{-1}; ///< the port of a switch at "from"; -1 for a host
        int64_t toPort{-1};   ///< the port of a switch at "to"; -1 for a host
        std::string rate;     ///< DataRate of the channel
        std::string delay;    ///< Delay of the channel
        std::string framing;  ///< Framing of the channel: None or Ethernet
    };

    /// An application on a host
    struct Application
    {
        std::string type;     ///< udp-echo-server, udp-echo-client, udp-server, ...
        std::string host;     ///< the host it runs on
        std::string to;       ///< the host it sends to; empty for a server or sink
        uint16_t port{0};     ///< the port it sends to or listens on
        std::string protocol; ///< udp or tcp
        Time start;           ///< when it starts
        Time stop;            ///< when it stops
        /// attributes of the application, as text
        std::vector<std::pair<std::string, std::string>> attributes;
    };

    /// What an application sent and received; -1 where it does not count
    struct AppResult
    {
        int64_t txPackets{-1}; ///< packets sent
        int64_t txBytes{-1};   ///< bytes sent (payload)
        int64_t rxPackets{-1}; ///< packets received
        int64_t rxBytes{-1};   ///< bytes received (payload)
        int64_t lost{-1};      ///< udp-server: packets lost by their sequence numbers
    };

    P4Scenario();
    ~P4Scenario();
    P4Scenario(const P4Scenario&) = delete;
    P4Scenario& operator=(const P4Scenario&) = delete;

    /**
     * \brief Read and check a scenario file (JSON)
     * \param path the file
     * \param baseDir the folder that relative paths in the file start from;
     *        empty for the folder of the file
     *
     * A path in the file is absolute, relative to \p baseDir, or starts with
     * "p4sim:" for the folder of P4sim. Throws P4ScenarioError.
     */
    void Load(const std::string& path, const std::string& baseDir = "");

    /**
     * \brief Read and check a scenario (JSON) from a string
     * \param json the scenario
     * \param baseDir the folder that relative paths in it start from
     */
    void LoadString(const std::string& json, const std::string& baseDir);

    /// Write the results into \p dir instead of output.dir of the scenario
    void SetOutputDir(const std::string& dir);

    /// Create the network, the applications and the traces. Throws P4ScenarioError.
    void Build();

    /**
     * \brief Run the simulation to the stop time, write the results into the
     * output folder and destroy the simulator. Throws P4ScenarioError.
     */
    void Run();

    const std::string& GetName() const;      ///< \return the name of the scenario
    const std::string& GetOutputDir() const; ///< \return the folder of the results
    Time GetStopTime() const;                ///< \return when the simulation stops
    uint32_t GetThreads() const;             ///< \return parallel.threads, 0 if none
    const std::string& GetRouting() const;   ///< \return routing: ecmp, single-path, or empty
    const std::vector<Switch>& GetSwitches() const;          ///< \return the switches
    const std::vector<Host>& GetHosts() const;               ///< \return the hosts
    const std::vector<Link>& GetLinks() const;               ///< \return the links
    const std::vector<Application>& GetApplications() const; ///< \return the applications
    /// \return the result of each application, after Run()
    const std::vector<AppResult>& GetAppResults() const;
    /// \return the files that Run() wrote, in the output folder
    const std::vector<std::string>& GetOutputFiles() const;

    /// \return the P4sim version this was built with, or "unknown"
    static std::string GetP4simVersion();
    /// \return whether this P4sim has the queue traces that output.queues needs
    static bool HasQueueTraces();
    /// \return whether this ns-3 has Unison's multithreaded simulator (parallel.threads)
    static bool HasUnison();
    /// \return the folder of p4sim-tools, where paths that start with "tools:" are
    static std::string GetToolsDir();

  private:
    void Parse(const Json::Value& root);
    Json::Value ExpandTopology(const Json::Value& topology) const;
    void ParseSwitches(const Json::Value& list);
    void ParseHosts(const Json::Value& list);
    void ParseLinks(const Json::Value& list, const Json::Value& defaults);
    void ParseApplications(const Json::Value& list);
    void ParseOutput(const Json::Value& output);
    void ComputeRoutes();
    std::string ResolvePath(const std::string& where, const std::string& path) const;
    int FindSwitch(const std::string& name) const; ///< \return its index, or -1
    int FindHost(const std::string& name) const;   ///< \return its index, or -1

    void BuildOutputDir();
    void BuildNodes();
    void BuildLinks();
    void BuildAddresses();
    void BuildApplications();
    void BuildOutputs();
    void WriteResults();
    void WriteFile(const std::string& name, const std::string& text, bool list = true);

    std::string m_name;                   ///< name
    std::string m_text;                   ///< the scenario as read
    std::string m_baseDir;                ///< folder of relative paths
    std::string m_outputDir;              ///< folder of the results
    bool m_outputDirSet{false};           ///< SetOutputDir() was called
    uint32_t m_seed{1};                   ///< seed
    uint64_t m_run{1};                    ///< run
    Time m_stop;                          ///< stop
    bool m_staticArp{true};               ///< static_arp
    uint32_t m_threads{0};                ///< parallel.threads
    Time m_lookahead;                     ///< parallel.lookahead
    std::vector<std::string> m_pcapHosts; ///< output.pcap
    bool m_flows{true};                   ///< output.flows
    bool m_queues{false};                 ///< output.queues
    std::string m_routing;                ///< routing: ecmp, single-path, or empty
    std::string m_network;                ///< the network that the topology made, as JSON

    std::vector<Switch> m_switches;                  ///< switches
    std::map<std::string, uint32_t> m_switchByName;  ///< switches by name
    std::map<std::string, uint32_t> m_hostByName;    ///< hosts by name
    std::vector<Host> m_hosts;                       ///< hosts
    std::vector<Link> m_links;                       ///< links
    std::vector<Application> m_apps;                 ///< applications
    std::vector<Ptr<ns3::Application>> m_appObjects; ///< the applications, after Build()
    std::vector<AppResult> m_results;                ///< their results
    std::vector<std::string> m_outputFiles;          ///< files written
    bool m_loaded{false};                            ///< Load() succeeded
    bool m_built{false};                             ///< Build() was called

    std::unique_ptr<P4ScenarioFlowLog> m_flowLog;   ///< output.flows
    std::unique_ptr<P4ScenarioQueueLog> m_queueLog; ///< output.queues
};

} // namespace ns3

#endif // P4_SCENARIO_H
