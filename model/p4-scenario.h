/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4_SCENARIO_H
#define P4_SCENARIO_H

#include "p4-int-collector.h"
#include "p4-sampler.h"
#include "p4-traffic.h"
#include "p4-workload.h"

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
 * applications, streams and workloads on the hosts, and the results to write.
 * The runner p4sim-scenario reads the file as JSON; python/p4sim_scenario.py
 * converts YAML.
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

    /// A stream of frames that a host sends with P4TrafficSender (key streams)
    struct Stream
    {
        std::string name;                 ///< its name
        std::string from;                 ///< the host that sends it
        std::string to;                   ///< the host its addresses are for; empty for none
        std::vector<std::string> headers; ///< the names of its headers, outer first
        P4TrafficTemplate frames;         ///< its frames
        Time interval;                    ///< the time between two frames, or its mean
        bool poisson{false};              ///< exponential times between the frames
        uint64_t packets{0};              ///< the most frames to send; 0 for no limit
        Time start;                       ///< when it starts
        Time stop;                        ///< when it stops
    };

    /// What a stream sent and what reached the hosts, after Run()
    struct StreamResult
    {
        uint64_t txPackets{0};   ///< frames sent
        uint64_t txBytes{0};     ///< their bytes, outer Ethernet headers included
        uint64_t rxPackets{0};   ///< frames that reached a host
        uint64_t rxBytes{0};     ///< their bytes, outer Ethernet headers included
        uint64_t reordered{0};   ///< frames that came after a later frame of the stream
        int64_t delaySum{0};     ///< the sum of their delays, in ns
        int64_t delayMin{0};     ///< the shortest delay
        int64_t delayMax{0};     ///< the longest delay
        int64_t jitterSum{0};    ///< the differences between consecutive delays
        uint64_t jitterCount{0}; ///< how many differences
        int64_t firstTx{-1};     ///< when the first frame was sent
        int64_t lastRx{-1};      ///< when the last frame arrived
    };

    /// Flows of TCP between hosts (key workloads)
    struct Workload
    {
        std::string name;            ///< its name
        std::vector<uint32_t> hosts; ///< the hosts that send and receive, by index
        P4FlowSizeCdf sizes;         ///< the sizes of the flows
        double load{0};              ///< of the links of the hosts, from 0 to 1
        std::string pattern;         ///< random, permutation or incast
        int64_t to{-1};              ///< incast: the host that all flows go to
        uint16_t port{0};            ///< the TCP port of the receivers
        uint64_t flows{0};           ///< the most flows; 0 for no limit
        Time start;                  ///< when the first flow may start
        Time stop;                   ///< no flow starts at or after it
    };

    /// A flow of a workload, after Build()
    struct WorkloadFlow
    {
        uint32_t workload{0}; ///< its workload
        uint32_t from{0};     ///< the host that sends it
        uint32_t to{0};       ///< the host that receives it
        uint64_t size{0};     ///< its bytes, 16 or more
        Time start;           ///< when it opens its connection
        int64_t idealNs{0};   ///< how long it takes alone in the network (fct.csv)
    };

    /// What a flow of a workload did, after Run()
    struct WorkloadFlowResult
    {
        uint64_t rxBytes{0}; ///< the bytes that arrived
        int64_t endNs{-1};   ///< when the last one arrived; -1 if not all did
    };

    /// The outcome of a check of the results (key expect), after Run()
    struct ExpectResult
    {
        /// the check and its rows, such as "expect[1] streams.csv where name = tenant-a"
        std::string what;
        bool holds{false};  ///< whether it holds
        std::string reason; ///< why it does not hold; empty when it does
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
     * output folder, check them against key expect, and destroy the simulator.
     * Throws P4ScenarioError; a check that does not hold is in GetExpectResults().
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
    const std::vector<Stream>& GetStreams() const;           ///< \return the streams
    const std::vector<Workload>& GetWorkloads() const;       ///< \return the workloads
    /// \return the flows of the workloads, in the order they start, after Build()
    const std::vector<WorkloadFlow>& GetWorkloadFlows() const;
    /// \return the result of each application, after Run()
    const std::vector<AppResult>& GetAppResults() const;
    /// \return the result of each stream, after Run()
    const std::vector<StreamResult>& GetStreamResults() const;
    /// \return the result of each flow of the workloads, after Run()
    const std::vector<WorkloadFlowResult>& GetWorkloadFlowResults() const;
    /// \return the files that Run() wrote, in the output folder
    const std::vector<std::string>& GetOutputFiles() const;
    /// \return the outcome of each check of key expect, after Run()
    const std::vector<ExpectResult>& GetExpectResults() const;

    /// \return the P4sim version this was built with, or "unknown"
    static std::string GetP4simVersion();
    /// \return whether this P4sim has the queue traces that output.queues needs
    static bool HasQueueTraces();
    /// \return whether this ns-3 has Unison's multithreaded simulator (parallel.threads)
    static bool HasUnison();
    /// \return the folder of p4sim-tools, where paths that start with "tools:" are
    static std::string GetToolsDir();

  private:
    /// What a check of key expect compares a cell, the number of rows, or a value
    /// of a column over the rows, such as its mean, with
    struct ExpectValue
    {
        std::string column;    ///< the column; empty for the number of rows
        std::string aggregate; ///< mean, median, sum or p<N> of the column; empty for each cell
        double percentile{0};  ///< p<N>, median: N
        bool isText{false};    ///< a text, which the cell must equal
        std::string text;      ///< the text, or the numbers as the message gives them
        double min{0};         ///< the smallest number
        double max{0};         ///< the largest number
        bool hasMin{false};    ///< min is given
        bool hasMax{false};    ///< max is given
    };

    /// output.queue_depth, output.counters or output.registers
    struct Sampling
    {
        Time every;                     ///< the time between two samples; 0 for none
        std::vector<uint32_t> switches; ///< the switches it samples
        /// counters, registers: what to read, for each of the switches
        std::vector<std::vector<P4SwitchSampler::Array>> arrays;
    };

    /// Key int: in-band network telemetry of p4/ipv4-router-int
    struct Int
    {
        /// A UDP flow that the switches watch
        struct Flow
        {
            uint32_t from{0}; ///< its sender, a host
            uint32_t to{0};   ///< its receiver, a host
            uint16_t port{0}; ///< its UDP destination port
        };

        bool on{false};          ///< the scenario has int
        uint32_t collector{0};   ///< the host that gets the reports
        uint16_t port{32766};    ///< their UDP port
        uint32_t maxHops{8};     ///< the most switches that add their metadata
        std::vector<Flow> flows; ///< the flows
    };

    /// A check of key expect
    struct Expect
    {
        std::string what;                ///< "expect[1] streams.csv where name = tenant-a"
        std::string file;                ///< apps, flows, streams, queues, fct, ...
        std::vector<ExpectValue> select; ///< where: the rows it checks
        std::vector<ExpectValue> checks; ///< rows, then the columns
    };

    void Parse(const Json::Value& root);
    Json::Value ExpandTopology(const Json::Value& topology) const;
    void ParseSwitches(const Json::Value& list);
    void ParseHosts(const Json::Value& list);
    void ParseLinks(const Json::Value& list, const Json::Value& defaults);
    void ParseApplications(const Json::Value& list);
    void ParseOutput(const Json::Value& output);
    /**
     * Key output.queue_depth, output.counters or output.registers
     * \param where its place in the scenario
     * \param value its value
     * \param kind empty for queue_depth, else "counter" or "register"
     * \return what it samples
     */
    Sampling ParseSampling(const std::string& where,
                           const Json::Value& value,
                           const std::string& kind) const;
    /// Start the samplers of output.queue_depth, output.counters and output.registers
    void BuildSamplers();
    /// Write queue_depth.csv, counters.csv and registers.csv
    void WriteSamples();
    void ParseInt(const Json::Value& value);
    /// Start the collector of key int
    void BuildInt();
    /// Write the rows of a report of the collector into int.csv
    void IntReport(const P4IntCollector::Report& report);
    void ParseStreams(const Json::Value& list);
    void ParseTcp(const Json::Value& tcp);
    void ParseWorkloads(const Json::Value& list);
    void ParseExpect(const Json::Value& list);
    void ComputeRoutes();

    /// The links and the switches between two hosts
    struct Path
    {
        std::vector<uint32_t> links;    ///< the links, from the sender on
        std::vector<uint32_t> switches; ///< the switches, from the sender on
    };

    /// \return the path from host \p from to host \p to with the fewest links, and the
    /// shortest delay among those
    Path HostPath(uint32_t from, uint32_t to) const;
    /// \return how long a flow of \p bytes takes on \p path alone, in ns (fct.csv, ideal_ns)
    int64_t IdealFlowTime(const Path& path, uint64_t bytes) const;
    std::string ResolvePath(const std::string& where, const std::string& path) const;
    int FindSwitch(const std::string& name) const; ///< \return its index, or -1
    int FindHost(const std::string& name) const;   ///< \return its index, or -1

    void BuildOutputDir();
    void BuildNodes();
    void BuildLinks();
    void BuildAddresses();
    void BuildTcp();
    /// Puts back the defaults of ns-3 that BuildTcp() set
    void RestoreDefaults();
    void BuildApplications();
    void BuildStreams();
    void BuildWorkloads();
    void BuildOutputs();
    void WriteResults();
    void CheckResults();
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
    Sampling m_queueDepth;                ///< output.queue_depth
    Sampling m_counters;                  ///< output.counters
    Sampling m_registers;                 ///< output.registers
    std::string m_routing;                ///< routing: ecmp, single-path, or empty
    std::string m_routerProgram;          ///< the program of routing
    Int m_int;                            ///< int
    uint32_t m_ecnThreshold{0};           ///< ecn.threshold; 0 for none
    std::string m_network;                ///< the network that the topology made, as JSON
    std::string m_tcpCongestion;          ///< tcp.congestion: an ns-3 TypeId; empty for ns-3's
    uint32_t m_tcpSegmentSize{0};         ///< tcp.segment_size; 0 for ns-3's
    Time m_tcpMinRto;                     ///< tcp.min_rto; 0 for ns-3's
    std::string m_tcpEcn;                 ///< tcp.ecn: On or Off; empty for ns-3's
    Time m_tcpDelayedAck;                 ///< tcp.delayed_ack as a time; 0 for ns-3's
    bool m_tcpAckEach{false};             ///< tcp.delayed_ack: false, an ACK for each segment
    /// The defaults that BuildTcp() set, by path, with their values before
    std::vector<std::pair<std::string, Ptr<AttributeValue>>> m_savedDefaults;

    std::vector<Switch> m_switches;                  ///< switches
    std::map<std::string, uint32_t> m_switchByName;  ///< switches by name
    std::map<std::string, uint32_t> m_hostByName;    ///< hosts by name
    std::vector<Host> m_hosts;                       ///< hosts
    std::vector<Link> m_links;                       ///< links
    std::vector<Application> m_apps;                 ///< applications
    std::vector<Ptr<ns3::Application>> m_appObjects; ///< the applications, after Build()
    std::vector<AppResult> m_results;                ///< their results
    std::vector<Stream> m_streams;                   ///< streams
    std::vector<StreamResult> m_streamResults;       ///< their results
    std::vector<Ptr<P4TrafficSender>> m_senders;     ///< their senders, after Build()
    std::vector<Ptr<P4TrafficReceiver>> m_receivers; ///< the receivers of the hosts
    /// UDP ports that get the outer UDP of a stream: (host, port), for discarding sinks
    std::vector<std::pair<uint32_t, uint16_t>> m_discards;
    std::vector<Workload> m_workloads;                 ///< workloads
    std::vector<WorkloadFlow> m_workloadFlows;         ///< their flows, after Build()
    std::vector<WorkloadFlowResult> m_workloadResults; ///< their results, after Run()
    std::vector<Ptr<P4FlowReceiver>> m_flowReceivers;  ///< after Build()
    std::vector<std::string> m_outputFiles;            ///< files written
    std::vector<Expect> m_expects;                     ///< expect
    std::vector<ExpectResult> m_expectResults;         ///< their outcome, after Run()
    bool m_loaded{false};                              ///< Load() succeeded
    bool m_built{false};                               ///< Build() was called

    std::unique_ptr<P4ScenarioFlowLog> m_flowLog;   ///< output.flows
    std::unique_ptr<P4ScenarioQueueLog> m_queueLog; ///< output.queues
    /// The samplers of the switches, by switch; null for a switch without samples
    std::vector<std::unique_ptr<P4SwitchSampler>> m_samplers;
    Ptr<P4IntCollector> m_intCollector;           ///< key int, after Build()
    std::map<uint32_t, uint32_t> m_hostByAddress; ///< key int: hosts by IPv4 address
    std::vector<std::string> m_intRows;           ///< key int: the rows of int.csv
    uint64_t m_intReports{0};                     ///< key int: the reports so far
};

} // namespace ns3

#endif // P4_SCENARIO_H
