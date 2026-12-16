/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#include "p4-scenario.h"

#include "ns3/applications-module.h"
#include "ns3/core-module.h"
#include "ns3/eth-net-device.h"
#include "ns3/format-utils.h"
#include "ns3/internet-module.h"
#include "ns3/network-module.h"
#include "ns3/p4-helper.h"
#include "ns3/p4-switch-net-device.h"
#include "ns3/packet-socket-factory.h"
#include "ns3/packet-socket-helper.h"
#include "ns3/switched-ethernet-channel.h"
#include "ns3/switched-ethernet-helper.h"
#include "ns3/traffic-control-helper.h"

// P4sim's version header came with the queue traces of the switches
#if __has_include("ns3/p4sim-version.h")
#include "ns3/p4sim-version.h"
#define P4SIM_TOOLS_HAVE_QUEUE_TRACES 1
#endif

#ifdef P4SIM_TOOLS_MTP
#include "ns3/p4-mtp-helper.h"
#endif

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <json/json.h>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <tuple>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("P4Scenario");

/// The queue traces of the switches for queues.csv, one list per switch, so
/// that switches in different threads of Unison do not write into one list
class P4ScenarioQueueLog
{
  public:
#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
    /// An event in a queue
    struct Row
    {
        int64_t time;          ///< when, in ns
        char event;            ///< E(nqueue), D(equeue) or X (drop)
        P4QueueTraceInfo info; ///< what the switch reported
    };

    /// A trace sink of one switch and one event
    struct Probe
    {
        P4ScenarioQueueLog* log; ///< the log
        uint32_t sw;             ///< the switch
        char event;              ///< the event
    };

    std::vector<std::vector<Row>> rows; ///< the events of each switch
    std::deque<Probe> probes;           ///< the sinks; a deque keeps their addresses
#endif
};

/**
 * The IPv4 packets that the hosts send and receive, for flows.csv. A received
 * packet is matched to the packet sent by its addresses, protocol and IPv4
 * identification, which P4 programs keep. ns-3's flow monitor marks packets
 * with a packet tag instead, which does not pass a P4 switch: the switch sends
 * a new packet.
 */
class P4ScenarioFlowLog
{
  public:
    /// A flow: addresses, protocol and ports
    struct Key
    {
        uint32_t src;     ///< source address
        uint32_t dst;     ///< destination address
        uint8_t protocol; ///< IP protocol
        uint16_t srcPort; ///< source port (UDP, TCP), else 0
        uint16_t dstPort; ///< destination port (UDP, TCP), else 0

        bool operator<(const Key& other) const
        {
            return std::tie(src, dst, protocol, srcPort, dstPort) <
                   std::tie(other.src, other.dst, other.protocol, other.srcPort, other.dstPort);
        }
    };

    /// What a flow sent and received
    struct Flow
    {
        uint32_t id{0};        ///< 1, 2, ... in the order the flows appear
        uint64_t txPackets{0}; ///< packets sent
        uint64_t txBytes{0};   ///< their bytes, IPv4 header included
        uint64_t rxPackets{0}; ///< packets received
        uint64_t rxBytes{0};   ///< their bytes, IPv4 header included
        uint64_t delayed{0};   ///< received packets matched to the packet sent
        int64_t delaySum{0};   ///< their delays, in ns
        int64_t delayMin{0};   ///< the shortest delay
        int64_t delayMax{0};   ///< the longest delay
        int64_t jitterSum{0};  ///< the differences between consecutive delays
        int64_t lastDelay{0};  ///< the delay of the last packet
        int64_t firstTx{-1};   ///< when the first packet was sent
        int64_t lastRx{-1};    ///< when the last packet was received
    };

    /// \return the flow of \p key, a new one the first time
    Flow& Get(const Key& key)
    {
        auto [it, added] = flows.try_emplace(key);
        if (added)
        {
            it->second.id = flows.size();
        }
        return it->second;
    }

    std::map<Key, Flow> flows; ///< the flows
    bool streams{false};       ///< the scenario has streams, whose frames flows.csv leaves out
    uint32_t intCollector{0};  ///< key int: the address of the collector
    uint16_t intPort{0}; ///< the UDP port of its reports, which flows.csv leaves out; 0 for none
    /// The packets on their way: (source, destination, protocol, identification) => sent, in ns
    std::map<std::tuple<uint32_t, uint32_t, uint8_t, uint16_t>, int64_t> sent;
};

namespace
{

/// The architectures of P4SwitchNetDevice that a scenario names
const std::vector<std::pair<std::string, uint32_t>> ARCHITECTURES = {
    {"v1model", P4SWITCH_ARCH_V1MODEL},
    {"psa", P4SWITCH_ARCH_PSA},
    {"pna", P4NIC_ARCH_PNA},
};

/// The applications and their keys
const std::vector<std::pair<std::string, std::vector<std::string>>> APPLICATIONS = {
    {"udp-echo-server", {"type", "host", "port", "start", "stop"}},
    {"udp-echo-client",
     {"type", "host", "to", "port", "packets", "interval", "size", "start", "stop"}},
    {"udp-server", {"type", "host", "port", "start", "stop"}},
    {"udp-client", {"type", "host", "to", "port", "packets", "interval", "size", "start", "stop"}},
    {"packet-sink", {"type", "host", "port", "protocol", "start", "stop"}},
    {"onoff",
     {"type",
      "host",
      "to",
      "port",
      "protocol",
      "rate",
      "size",
      "bytes",
      "on_time",
      "off_time",
      "start",
      "stop"}},
    {"bulk-send", {"type", "host", "to", "port", "size", "bytes", "start", "stop"}},
};

/// IP protocol numbers (IANA); ns-3.49 deprecates UdpL4Protocol::PROT_NUMBER
constexpr uint8_t IP_TCP = 6;
constexpr uint8_t IP_UDP = 17;

const std::regex TIME_RE("^[0-9]+(\\.[0-9]+)?(s|ms|us|ns)$");
const std::regex RATE_RE("^[0-9]+(\\.[0-9]+)?(bps|kbps|Kbps|Mbps|Gbps)$");
const std::regex NAME_RE("^[A-Za-z][A-Za-z0-9_.-]*$");
const std::regex MAC_RE("^([0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}$");
const std::regex IPV4_RE("^([0-9]{1,3})\\.([0-9]{1,3})\\.([0-9]{1,3})\\.([0-9]{1,3})$");
const std::regex VERSION_RE("^([0-9]{1,4})\\.([0-9]{1,4})(\\.([0-9]{1,4}))?$");

/// Stop with a mistake at \p where in the scenario
[[noreturn]] void
Fail(const std::string& where, const std::string& what)
{
    throw P4ScenarioError(where.empty() ? what : where + ": " + what);
}

std::string
Quote(const std::string& text)
{
    return "\"" + text + "\"";
}

std::string
Join(const std::vector<std::string>& items, const std::string& separator = ", ")
{
    std::string text;
    for (const auto& item : items)
    {
        text += (text.empty() ? "" : separator) + item;
    }
    return text;
}

std::string
Key(const std::string& where, const std::string& key)
{
    return where.empty() ? key : where + "." + key;
}

std::string
Item(const std::string& where, uint32_t index)
{
    return where + "[" + std::to_string(index) + "]";
}

/// What a JSON value is, for the messages
std::string
Kind(const Json::Value& value)
{
    switch (value.type())
    {
    case Json::nullValue:
        return "nothing (null)";
    case Json::intValue:
    case Json::uintValue:
    case Json::realValue:
        return "a number";
    case Json::stringValue:
        return Quote(value.asString());
    case Json::booleanValue:
        return value.asBool() ? "true" : "false";
    case Json::arrayValue:
        return "a list";
    case Json::objectValue:
        return "a mapping";
    }
    return "a value";
}

/// A time such as "2s", "100ms", "10us" or "500ns"
Time
ParseTime(const std::string& where, const Json::Value& value)
{
    if (!value.isString() || !std::regex_match(value.asString(), TIME_RE))
    {
        Fail(where,
             "expected a time such as \"2s\", \"100ms\", \"10us\" or \"500ns\", got " +
                 Kind(value));
    }
    return Time(value.asString());
}

/// \return \p time in seconds, without losing nanoseconds
std::string
Seconds17(Time time)
{
    std::ostringstream text;
    text << std::setprecision(17) << time.GetSeconds();
    return text.str();
}

/// An IPv4 address as a number; fails unless \p text is one
uint32_t
ParseIpv4(const std::string& where, const std::string& text)
{
    std::smatch m;
    if (!std::regex_match(text, m, IPV4_RE))
    {
        Fail(where, "expected an IPv4 address such as 10.0.0.1, got " + Quote(text));
    }
    uint32_t address = 0;
    for (int i = 1; i <= 4; i++)
    {
        uint32_t byte = std::stoul(m[i].str());
        if (byte > 255)
        {
            Fail(where, Quote(text) + " is not an IPv4 address");
        }
        address = (address << 8) | byte;
    }
    return address;
}

uint32_t
PrefixMask(uint32_t prefix)
{
    return prefix == 0 ? 0 : ~uint32_t(0) << (32 - prefix);
}

std::string
MacText(const std::string& where, const Json::Value& value)
{
    if (!value.isString() || !std::regex_match(value.asString(), MAC_RE))
    {
        Fail(where,
             "expected a MAC address such as \"00:00:00:00:00:01\", got " + Kind(value) +
                 (value.isNumeric() ? " (quote MAC addresses in YAML)" : ""));
    }
    std::string mac = value.asString();
    std::transform(mac.begin(), mac.end(), mac.begin(), [](unsigned char c) {
        return std::tolower(c);
    });
    return mac;
}

/// The default MAC address of host \p index: 00:00:00:00:HH:LL with HHLL = index + 1
std::string
DefaultMac(uint32_t index)
{
    std::ostringstream mac;
    mac << "00:00:00:00:" << std::hex << std::setfill('0') << std::setw(2)
        << ((index + 1) >> 8 & 0xff) << ":" << std::setw(2) << ((index + 1) & 0xff);
    return mac.str();
}

/// The MAC address of switch \p index in the routes: 00:00:00:01:HH:LL with HHLL = index + 1
std::string
RouterMac(uint32_t index)
{
    std::ostringstream mac;
    mac << "00:00:00:01:" << std::hex << std::setfill('0') << std::setw(2)
        << ((index + 1) >> 8 & 0xff) << ":" << std::setw(2) << ((index + 1) & 0xff);
    return mac.str();
}

/// The entries of ECMP group \p group of switch \p sw, whose \p members next hops have
/// 16 entries each: the member of each entry, in an order of the switch. The switches hash
/// the same fields of a packet; with one entry per member, in the same order everywhere, a
/// flow would take the same member at each switch, and in a fat tree the core switches
/// behind the second member of the first aggregation switch, and behind the first of the
/// second, would carry nothing. An order of its own at each switch makes their choices
/// independent.
std::vector<uint32_t>
EcmpSlots(uint32_t sw, uint32_t group, uint32_t members)
{
    std::vector<uint32_t> slots(members * 16);
    for (uint32_t i = 0; i < slots.size(); i++)
    {
        slots[i] = i % members;
    }
    // Fisher-Yates with splitmix64, which gives the same order on every platform
    uint64_t state = (uint64_t(sw) << 32) | group;
    auto next = [&state]() {
        uint64_t z = (state += 0x9e3779b97f4a7c15ULL);
        z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
        z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
        return z ^ (z >> 31);
    };
    for (uint32_t i = slots.size() - 1; i > 0; i--)
    {
        std::swap(slots[i], slots[next() % (i + 1)]);
    }
    return slots;
}

/// \return \p address in dotted decimal
std::string
Ipv4Text(uint32_t address)
{
    return std::to_string(address >> 24) + "." + std::to_string(address >> 16 & 0xff) + "." +
           std::to_string(address >> 8 & 0xff) + "." + std::to_string(address & 0xff);
}

/// The program whose tables routing fills
const std::string ROUTER_PROGRAM = "tools:p4/ipv4-router/ipv4-router.json";
/// The program of routing with key int
const std::string INT_PROGRAM = "tools:p4/ipv4-router-int/ipv4-router-int.json";

/// The results that expect checks: the header line of each CSV file
const std::map<std::string, std::string> RESULT_COLUMNS{
    {"apps", "app,type,host,to,port,start_ns,stop_ns,tx_packets,tx_bytes,rx_packets,rx_bytes,lost"},
    {"flows",
     "flow,src_host,dst_host,src,dst,protocol,src_port,dst_port,tx_packets,tx_bytes,rx_packets,"
     "rx_bytes,lost_packets,delay_mean_ns,delay_min_ns,delay_max_ns,jitter_mean_ns,first_tx_ns,"
     "last_rx_ns"},
    {"streams",
     "stream,name,from,to,tx_packets,tx_bytes,rx_packets,rx_bytes,lost_packets,reordered_packets,"
     "delay_mean_ns,delay_min_ns,delay_max_ns,jitter_mean_ns,first_tx_ns,last_rx_ns"},
    {"queues",
     "time_ns,switch,event,port,queue,bytes,queue_depth,port_backlog,sojourn_ns,packet,copy"},
    {"fct", "flow,workload,from,to,size_bytes,start_ns,end_ns,fct_ns,ideal_ns,slowdown,rx_bytes"},
    {"queue_depth", "time_ns,switch,port,packets,bytes,max_packets,max_bytes"},
    {"counters", "time_ns,switch,counter,index,packets,bytes"},
    {"registers", "time_ns,switch,register,index,value"},
    {"int",
     "time_ns,report,flow,from,to,hop,switch,ingress_port,egress_port,hop_latency_ns,queue,"
     "queue_packets"},
};

/// The results files that expect checks, for the messages
const std::string RESULT_FILES =
    "apps, flows, streams, queues, queue_depth, counters, registers, int or fct";

/// A counter or register array of a P4 program
struct ProgramArray
{
    std::string name; ///< its name, as in the BMv2 JSON
    uint64_t size;    ///< its indexes
    bool direct;      ///< a direct counter, which belongs to the entries of a table
};

/**
 * \return the counter arrays (\p kind "counter") or the register arrays
 * ("register") of the BMv2 JSON of a program
 */
std::vector<ProgramArray>
ProgramArrays(const std::string& where, const std::string& path, const std::string& kind)
{
    std::ifstream in(path);
    Json::CharReaderBuilder builder;
    Json::Value root;
    std::string errors;
    if (!in || !Json::parseFromStream(builder, in, &root, &errors) || !root.isObject())
    {
        Fail(where, "cannot read the program " + Quote(path) + " as BMv2 JSON");
    }
    std::vector<ProgramArray> arrays;
    for (const auto& array : root[kind + "_arrays"])
    {
        if (array.isObject() && array["name"].isString() && array["size"].isUInt64())
        {
            arrays.push_back({array["name"].asString(),
                              array["size"].asUInt64(),
                              array["is_direct"].isBool() && array["is_direct"].asBool()});
        }
    }
    return arrays;
}

/// The congestion controls of key tcp and their ns-3 types
const std::vector<std::pair<std::string, std::string>> CONGESTION_CONTROLS = {
    {"newreno", "ns3::TcpNewReno"},
    {"cubic", "ns3::TcpCubic"},
    {"dctcp", "ns3::TcpDctcp"},
    {"bbr", "ns3::TcpBbr"},
};

/// The first random stream of the workloads: workload n draws from streams 2^20 + 4n to 2^20 + 4n +
/// 2
constexpr int64_t WORKLOAD_STREAMS = int64_t(1) << 20;

/// The default TCP port of the receivers of workload n: 7000 + n
constexpr uint32_t WORKLOAD_PORT = 7000;

/// \return the default of attribute \p name of \p tid now, Config::SetDefault included
Ptr<const AttributeValue>
CurrentDefault(TypeId tid, const std::string& name)
{
    TypeId::AttributeInformation info;
    if (!tid.LookupAttributeByName(name, &info))
    {
        Fail("", "internal error: " + tid.GetName() + " has no attribute " + Quote(name));
    }
    return info.initialValue;
}

/// \return the value of percentile \p p (0 to 100) of \p values, by nearest rank; sorts them
double
Percentile(std::vector<double>& values, double p)
{
    std::sort(values.begin(), values.end());
    auto rank = int64_t(std::ceil(p / 100 * values.size()));
    return values[std::clamp<int64_t>(rank - 1, 0, values.size() - 1)];
}

/// \return \p time in the largest unit of s, ms, us and ns that holds it whole, such as 200ms
std::string
ShortTime(Time time)
{
    const int64_t ns = time.GetNanoSeconds();
    for (const auto& [unit, size] : std::vector<std::pair<std::string, int64_t>>{{"s", 1000000000},
                                                                                 {"ms", 1000000},
                                                                                 {"us", 1000}})
    {
        if (ns % size == 0)
        {
            return std::to_string(ns / size) + unit;
        }
    }
    return std::to_string(ns) + "ns";
}

/// \return the cells of a line of a results file; no cell has a comma
std::vector<std::string>
SplitCsv(const std::string& line)
{
    std::vector<std::string> cells(1);
    for (char c : line)
    {
        if (c == ',')
        {
            cells.emplace_back();
        }
        else if (c != '\r')
        {
            cells.back() += c;
        }
    }
    return cells;
}

/// \return \p number as the message of a check gives it: 967, 0.5
std::string
NumberText(double number)
{
    if (std::trunc(number) == number && std::fabs(number) < 1e15)
    {
        return std::to_string(int64_t(number));
    }
    std::ostringstream text;
    text << std::setprecision(15) << number;
    return text.str();
}

/// \return the number in \p cell, if it is one
std::optional<double>
CellNumber(const std::string& cell)
{
    if (cell.empty())
    {
        return std::nullopt;
    }
    char* end = nullptr;
    double number = std::strtod(cell.c_str(), &end);
    if (*end != '\0')
    {
        return std::nullopt;
    }
    return number;
}

/// The keys of a mapping in the scenario, checked against the keys it may have
class Fields
{
  public:
    Fields(const Json::Value& value, std::string where, const std::vector<std::string>& keys)
        : m_value(value),
          m_where(std::move(where))
    {
        if (!value.isObject())
        {
            Fail(m_where, "expected a mapping, got " + Kind(value));
        }
        for (const auto& key : value.getMemberNames())
        {
            if (std::find(keys.begin(), keys.end(), key) == keys.end())
            {
                Fail(m_where, "unknown key " + Quote(key) + " (known keys: " + Join(keys) + ")");
            }
        }
    }

    bool Has(const std::string& key) const
    {
        return m_value.isMember(key);
    }

    std::string Where(const std::string& key) const
    {
        return Key(m_where, key);
    }

    const std::string& Where() const
    {
        return m_where;
    }

    const Json::Value& Get(const std::string& key) const
    {
        if (!Has(key))
        {
            Fail(m_where, "missing key " + Quote(key));
        }
        return m_value[key];
    }

    std::string String(const std::string& key) const
    {
        const Json::Value& value = Get(key);
        if (!value.isString())
        {
            Fail(Where(key), "expected a string, got " + Kind(value));
        }
        return value.asString();
    }

    std::string String(const std::string& key, const std::string& fallback) const
    {
        return Has(key) ? String(key) : fallback;
    }

    uint64_t Uint(const std::string& key, uint64_t max) const
    {
        const Json::Value& value = Get(key);
        if (!value.isIntegral() || !value.isUInt64())
        {
            Fail(Where(key), "expected a whole number, 0 or more, got " + Kind(value));
        }
        uint64_t number = value.asUInt64();
        if (number > max)
        {
            Fail(Where(key),
                 std::to_string(number) + " is too large (at most " + std::to_string(max) + ")");
        }
        return number;
    }

    uint64_t Uint(const std::string& key, uint64_t max, uint64_t fallback) const
    {
        return Has(key) ? Uint(key, max) : fallback;
    }

    bool Bool(const std::string& key, bool fallback) const
    {
        if (!Has(key))
        {
            return fallback;
        }
        const Json::Value& value = m_value[key];
        if (!value.isBool())
        {
            Fail(Where(key), "expected true or false, got " + Kind(value));
        }
        return value.asBool();
    }

    Time Duration(const std::string& key) const
    {
        return ParseTime(Where(key), Get(key));
    }

  private:
    const Json::Value& m_value; ///< the mapping
    std::string m_where;        ///< its place in the scenario
};

/// \return the value of attribute \p name of \p tid, as text, after checking it
std::string
AttributeText(const std::string& where,
              const TypeId& tid,
              const std::string& name,
              const Json::Value& value)
{
    TypeId::AttributeInformation info;
    if (!tid.LookupAttributeByName(name, &info))
    {
        Fail(where, tid.GetName() + " has no attribute " + Quote(name));
    }
    std::string text;
    if (value.isString())
    {
        text = value.asString();
    }
    else if (value.isBool())
    {
        text = value.asBool() ? "true" : "false";
    }
    else if (value.isIntegral())
    {
        text =
            value.isUInt64() ? std::to_string(value.asUInt64()) : std::to_string(value.asInt64());
    }
    else if (value.isDouble())
    {
        std::ostringstream number;
        number << std::setprecision(17) << value.asDouble();
        text = number.str();
    }
    else
    {
        Fail(where, "expected a string, a number or true/false, got " + Kind(value));
    }
    // ns-3 stops the program on a number, time, rate or enum name that it
    // cannot read, instead of reporting it: check the text first
    static const std::map<std::string, std::pair<std::regex, std::string>> FORMATS{
        {"ns3::UintegerValue", {std::regex("^[0-9]+$"), "a whole number such as 128"}},
        {"ns3::IntegerValue", {std::regex("^[-+]?[0-9]+$"), "a whole number such as -1"}},
        {"ns3::DoubleValue",
         {std::regex("^[-+]?([0-9]+(\\.[0-9]*)?|\\.[0-9]+)([eE][-+]?[0-9]+)?$"),
          "a number such as 0.5"}},
        {"ns3::TimeValue", {TIME_RE, "a time such as \"10us\""}},
        {"ns3::DataRateValue", {RATE_RE, "a rate such as \"10Mbps\""}},
    };
    const std::string type = info.checker->GetValueTypeName();
    auto format = FORMATS.find(type);
    if (format != FORMATS.end())
    {
        if (!std::regex_match(text, format->second.first))
        {
            Fail(where, "expected " + format->second.second + ", got " + Quote(text));
        }
    }
    else if (type.rfind("ns3::EnumValue", 0) == 0) // ns3::EnumValue<T> from ns-3.41
    {
        std::vector<std::string> names;
        std::istringstream list(info.checker->GetUnderlyingTypeInformation()); // A|B|C
        for (std::string item; std::getline(list, item, '|');)
        {
            names.push_back(item);
        }
        if (std::find(names.begin(), names.end(), text) == names.end())
        {
            Fail(where, "expected one of " + Join(names) + ", got " + Quote(text));
        }
    }
    else if (type == "ns3::ObjectFactoryValue")
    {
        // ns3::<type>[<attribute>=<value>|...], such as the QueueScheduler of a switch
        static const std::regex FACTORY_RE("^([A-Za-z0-9_:<>]+)(\\[([^\\[\\]\\s]*)\\])?$");
        std::smatch match;
        TypeId object;
        if (!std::regex_match(text, match, FACTORY_RE) ||
            !TypeId::LookupByNameFailSafe(match[1].str(), &object))
        {
            Fail(where,
                 "expected a type of ns-3 and its attributes, such as "
                 "\"ns3::<type>[<attribute>=<value>|...]\", got " +
                     Quote(text));
        }
        std::istringstream list(match[3].str());
        for (std::string item; std::getline(list, item, '|');)
        {
            auto equals = item.find('=');
            if (equals == std::string::npos)
            {
                Fail(where, "expected <attribute>=<value>, got " + Quote(item));
            }
            AttributeText(where,
                          object,
                          item.substr(0, equals),
                          Json::Value(item.substr(equals + 1)));
        }
    }
    else if (type != "ns3::StringValue" && type != "ns3::BooleanValue")
    {
        Fail(where,
             tid.GetName() + "::" + name + " is a " + type +
                 "; a scenario sets only numbers, times, rates, true or false, strings and "
                 "names of enums");
    }
    if (!info.checker->CreateValidValue(StringValue(text)))
    {
        Fail(where, Quote(text) + " is not a valid value of " + tid.GetName() + "::" + name);
    }
    return text;
}

/// \return the attributes of P4SwitchNetDevice in \p attributes, a mapping at \p where
std::vector<std::pair<std::string, std::string>>
SwitchAttributes(const std::string& where, const Json::Value& attributes)
{
    if (!attributes.isObject())
    {
        Fail(where, "expected a mapping of attribute names to values, got " + Kind(attributes));
    }
    TypeId tid = P4SwitchNetDevice::GetTypeId();
    std::vector<std::pair<std::string, std::string>> result;
    for (const auto& name : attributes.getMemberNames())
    {
        if (name == "JsonPath" || name == "FlowTablePath" || name == "P4SwitchArch")
        {
            Fail(Key(where, name), "set it with the keys program, flow_table and arch of a switch");
        }
        result.emplace_back(name, AttributeText(Key(where, name), tid, name, attributes[name]));
    }
    return result;
}

/// A field of a header that streams know, and where its value comes from
struct HeaderField
{
    /// Where the value comes from when the stream does not give it
    enum Default
    {
        VALUE,         ///< value
        REQUIRED,      ///< nowhere: the stream gives it
        NEXT_TYPE,     ///< the EtherType of the next header
        NEXT_PROTOCOL, ///< the IP protocol of the next header
        UDP_PORT,      ///< 4789 before VXLAN; else the stream gives it
        LENGTH,        ///< the bytes from the header to the end of each frame
        CHECKSUM,      ///< the IPv4 header checksum of each frame
        SEQUENCE,      ///< the number of the frame, modulo 2^16
        SRC_MAC,       ///< the MAC address of the sender
        DST_MAC,       ///< of the receiver, or of the sender's gateway in the outer header
        SRC_IP,        ///< the address of the sender
        DST_IP,        ///< the address of the receiver
    };

    std::string name;  ///< its name
    uint32_t bits;     ///< its width
    Default from;      ///< where its value comes from
    uint64_t value{0}; ///< VALUE: the value
};

/// The headers that streams know, field by field
const std::map<std::string, std::vector<HeaderField>> HEADERS{
    {"ethernet",
     {{"dst", 48, HeaderField::DST_MAC},
      {"src", 48, HeaderField::SRC_MAC},
      {"type", 16, HeaderField::NEXT_TYPE}}},
    {"vlan",
     {{"pcp", 3, HeaderField::VALUE, 0},
      {"dei", 1, HeaderField::VALUE, 0},
      {"vid", 12, HeaderField::REQUIRED},
      {"type", 16, HeaderField::NEXT_TYPE}}},
    {"ipv4",
     {{"version", 4, HeaderField::VALUE, 4},
      {"ihl", 4, HeaderField::VALUE, 5},
      {"dscp", 6, HeaderField::VALUE, 0},
      {"ecn", 2, HeaderField::VALUE, 0},
      {"total_length", 16, HeaderField::LENGTH},
      {"identification", 16, HeaderField::SEQUENCE},
      {"flags", 3, HeaderField::VALUE, 0},
      {"fragment_offset", 13, HeaderField::VALUE, 0},
      {"ttl", 8, HeaderField::VALUE, 64},
      {"protocol", 8, HeaderField::NEXT_PROTOCOL},
      {"checksum", 16, HeaderField::CHECKSUM},
      {"src", 32, HeaderField::SRC_IP},
      {"dst", 32, HeaderField::DST_IP}}},
    {"udp",
     {{"src_port", 16, HeaderField::VALUE, 49152},
      {"dst_port", 16, HeaderField::UDP_PORT},
      {"length", 16, HeaderField::LENGTH},
      {"checksum", 16, HeaderField::VALUE, 0}}},
    {"vxlan",
     {{"flags", 8, HeaderField::VALUE, 0x08},
      {"reserved1", 24, HeaderField::VALUE, 0},
      {"vni", 24, HeaderField::REQUIRED},
      {"reserved2", 8, HeaderField::VALUE, 0}}},
};

/// The EtherType that a header of streams gets after \p next; -1 for none it knows
int64_t
NextEtherType(const std::string& next)
{
    return next == "vlan" ? 0x8100 : next == "ipv4" ? 0x0800 : next.empty() ? 0x88b5 : -1;
}

/// \return a MAC address in "aa:bb:cc:dd:ee:ff" as a number
uint64_t
MacNumber(const std::string& mac)
{
    std::string hex;
    std::copy_if(mac.begin(), mac.end(), std::back_inserter(hex), [](char c) { return c != ':'; });
    return std::stoull(hex, nullptr, 16);
}

/// \return a field value of \p bits bits: a number, a MAC or IPv4 address, or "0x" and hex digits
uint64_t
FieldNumber(const std::string& where, const Json::Value& value, uint32_t bits)
{
    static const std::regex HEX_RE("^0[xX][0-9a-fA-F]{1,16}$");
    const std::string expected =
        "expected a whole number, a MAC or IPv4 address, or hex digits such as \"0x88b5\", got ";
    uint64_t number = 0;
    if (value.isIntegral() && value.isUInt64())
    {
        number = value.asUInt64();
    }
    else if (value.isString() && std::regex_match(value.asString(), MAC_RE))
    {
        number = MacNumber(value.asString());
    }
    else if (value.isString() && std::regex_match(value.asString(), IPV4_RE))
    {
        number = ParseIpv4(where, value.asString());
    }
    else if (value.isString() && std::regex_match(value.asString(), HEX_RE))
    {
        number = std::stoull(value.asString().substr(2), nullptr, 16);
    }
    else
    {
        Fail(where,
             expected + (value.isNumeric() ? std::string("a number below 0 or with a fraction")
                                           : Kind(value)));
    }
    if (bits < 64 && number >> bits != 0)
    {
        Fail(where, std::to_string(number) + " does not fit in " + std::to_string(bits) + " bits");
    }
    return number;
}

/**
 * The value of a field of \p bits bits: a fixed value into \p fixed, or a value
 * that changes from frame to frame into \p change. \return whether it changes
 */
bool
FieldValue(const std::string& where,
           const Json::Value& value,
           uint32_t bits,
           uint64_t* fixed,
           P4TrafficTemplate::Field* change)
{
    if (!value.isObject())
    {
        *fixed = FieldNumber(where, value, bits);
        return false;
    }
    const std::vector<std::string> kinds{"increment", "random", "list"};
    if (value.size() != 1 ||
        std::find(kinds.begin(), kinds.end(), value.getMemberNames()[0]) == kinds.end())
    {
        Fail(where,
             "expected a value, or one of {increment: [first, last]}, {random: [smallest, "
             "largest]} and {list: [values]}");
    }
    const std::string kind = value.getMemberNames()[0];
    const Json::Value& values = value[kind];
    const std::string at = Key(where, kind);
    change->bits = bits;
    if (kind == "list")
    {
        if (!values.isArray() || values.empty())
        {
            Fail(at, "expected a list of values, got " + Kind(values));
        }
        change->kind = P4TrafficTemplate::Field::LIST;
        for (Json::ArrayIndex i = 0; i < values.size(); i++)
        {
            change->values.push_back(FieldNumber(Item(at, i), values[i], bits));
        }
        return true;
    }
    if (!values.isArray() || values.size() != 2)
    {
        Fail(at, "expected [first, last], got " + Kind(values));
    }
    change->kind = kind == "increment" ? P4TrafficTemplate::Field::INCREMENT
                                       : P4TrafficTemplate::Field::RANDOM;
    change->first = FieldNumber(Item(at, 0), values[0], bits);
    change->last = FieldNumber(Item(at, 1), values[1], bits);
    if (change->last < change->first)
    {
        Fail(at, "the last value is below the first");
    }
    return true;
}

/// \return \p number as a MAC address
Mac48Address
MacOf(uint64_t number)
{
    uint8_t bytes[6];
    for (uint32_t i = 0; i < 6; i++)
    {
        bytes[i] = uint8_t(number >> (40 - 8 * i));
    }
    Mac48Address mac;
    mac.CopyFrom(bytes);
    return mac;
}

/// The settings of a link: those of link_defaults, then those of the link
void
ReadLinkSettings(const Fields& fields, P4Scenario::Link* link)
{
    if (fields.Has("rate"))
    {
        const Json::Value& rate = fields.Get("rate");
        if (!rate.isString() || !std::regex_match(rate.asString(), RATE_RE))
        {
            Fail(fields.Where("rate"),
                 "expected a rate such as \"10Gbps\", \"100Mbps\" or \"64kbps\", got " +
                     Kind(rate));
        }
        if (DataRate(rate.asString()).GetBitRate() == 0)
        {
            Fail(fields.Where("rate"), "must be above 0");
        }
        link->rate = rate.asString();
    }
    if (fields.Has("delay"))
    {
        fields.Duration("delay");
        link->delay = fields.String("delay");
    }
    if (fields.Has("framing"))
    {
        std::string framing = fields.String("framing");
        if (framing != "none" && framing != "ethernet")
        {
            Fail(fields.Where("framing"), "expected none or ethernet, got " + Quote(framing));
        }
        link->framing = framing == "ethernet" ? "Ethernet" : "None";
    }
}

/// Count a packet that an application sent
void
CountTx(P4Scenario::AppResult* result, Ptr<const Packet> packet)
{
    result->txPackets++;
    result->txBytes += packet->GetSize();
}

/// Count a packet that an application received
void
CountRx(P4Scenario::AppResult* result, Ptr<const Packet> packet)
{
    result->rxPackets++;
    result->rxBytes += packet->GetSize();
}

/// Count a packet that an application received from an address
void
CountRxFrom(P4Scenario::AppResult* result, Ptr<const Packet> packet, const Address&)
{
    CountRx(result, packet);
}

void
ConnectTrace(Ptr<ns3::Application> app, const std::string& name, const CallbackBase& callback)
{
    if (!app->TraceConnectWithoutContext(name, callback))
    {
        Fail("",
             "internal error: " + app->GetInstanceTypeId().GetName() + " has no trace source " +
                 Quote(name));
    }
}

/// Count the packets that a server or sink receives
void
ConnectRx(Ptr<ns3::Application> app, P4Scenario::AppResult* result, bool rxHasAddress)
{
    // Newer ns-3 releases name the trace without the address RxWithoutAddress
    if (app->TraceConnectWithoutContext("RxWithoutAddress", MakeBoundCallback(&CountRx, result)))
    {
        return;
    }
    if (rxHasAddress)
    {
        ConnectTrace(app, "Rx", MakeBoundCallback(&CountRxFrom, result));
    }
    else
    {
        ConnectTrace(app, "Rx", MakeBoundCallback(&CountRx, result));
    }
}

/// The flow of an IPv4 packet; \p payload starts with its UDP or TCP header
P4ScenarioFlowLog::Key
FlowKey(const Ipv4Header& header, Ptr<const Packet> payload)
{
    P4ScenarioFlowLog::Key key{header.GetSource().Get(),
                               header.GetDestination().Get(),
                               header.GetProtocol(),
                               0,
                               0};
    // UDP and TCP headers start with the two ports
    if ((key.protocol == IP_UDP || key.protocol == IP_TCP) && header.GetFragmentOffset() == 0 &&
        payload->GetSize() >= 4)
    {
        uint8_t ports[4];
        payload->CopyData(ports, 4);
        key.srcPort = ports[0] << 8 | ports[1];
        key.dstPort = ports[2] << 8 | ports[3];
    }
    return key;
}

/// Log an IPv4 packet that a host sends (Ipv4L3Protocol's SendOutgoing)
void
LogSent(P4ScenarioFlowLog* log, const Ipv4Header& header, Ptr<const Packet> payload, uint32_t)
{
    int64_t now = Simulator::Now().GetNanoSeconds();
    P4ScenarioFlowLog::Flow& flow = log->Get(FlowKey(header, payload));
    if (flow.txPackets++ == 0)
    {
        flow.firstTx = now;
    }
    flow.txBytes += payload->GetSize() + header.GetSerializedSize();
    log->sent[{header.GetSource().Get(),
               header.GetDestination().Get(),
               header.GetProtocol(),
               header.GetIdentification()}] = now;
}

/// Log an IPv4 packet that a host receives (Ipv4L3Protocol's LocalDeliver)
void
LogReceived(P4ScenarioFlowLog* log, const Ipv4Header& header, Ptr<const Packet> payload, uint32_t)
{
    P4TrafficTemplate::Trailer trailer;
    if (log->streams && P4TrafficTemplate::ReadTrailer(payload, &trailer))
    {
        return; // a frame of a stream, in streams.csv
    }
    const P4ScenarioFlowLog::Key key = FlowKey(header, payload);
    if (log->intPort != 0 && key.dst == log->intCollector && key.protocol == IP_UDP &&
        key.dstPort == log->intPort)
    {
        return; // a report of key int, in int.csv
    }
    int64_t now = Simulator::Now().GetNanoSeconds();
    P4ScenarioFlowLog::Flow& flow = log->Get(key);
    flow.rxPackets++;
    flow.rxBytes += payload->GetSize() + header.GetSerializedSize();
    flow.lastRx = now;
    auto sent = log->sent.find({header.GetSource().Get(),
                                header.GetDestination().Get(),
                                header.GetProtocol(),
                                header.GetIdentification()});
    if (sent == log->sent.end())
    {
        return; // a copy that arrived already, or a packet that no host sent
    }
    int64_t delay = now - sent->second;
    log->sent.erase(sent);
    if (flow.delayed++ == 0)
    {
        flow.delayMin = flow.delayMax = delay;
    }
    else
    {
        flow.jitterSum += std::abs(delay - flow.lastDelay);
        flow.delayMin = std::min(flow.delayMin, delay);
        flow.delayMax = std::max(flow.delayMax, delay);
    }
    flow.delaySum += delay;
    flow.lastDelay = delay;
}

#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
/// Log an event of the queues of a switch
void
LogQueue(P4ScenarioQueueLog::Probe* probe, const P4QueueTraceInfo& info)
{
    probe->log->rows[probe->sw].push_back({Simulator::Now().GetNanoSeconds(), probe->event, info});
}
#endif

/// A count for a CSV file: empty where the application does not count
std::string
Cell(int64_t value)
{
    return value < 0 ? "" : std::to_string(value);
}

} // namespace

P4Scenario::P4Scenario() = default;

P4Scenario::~P4Scenario()
{
    RestoreDefaults();
}

void
P4Scenario::Load(const std::string& path, const std::string& baseDir)
{
    std::ifstream in(path);
    if (!in)
    {
        Fail("", "cannot read the scenario file " + Quote(path));
    }
    std::ostringstream text;
    text << in.rdbuf();
    std::string base = baseDir;
    if (base.empty())
    {
        base = std::filesystem::absolute(path).parent_path().string();
    }
    LoadString(text.str(), base);
}

void
P4Scenario::LoadString(const std::string& json, const std::string& baseDir)
{
    if (m_loaded || !m_switches.empty())
    {
        Fail("", "a P4Scenario reads one scenario; use a new one");
    }
    Json::CharReaderBuilder builder;
    Json::CharReaderBuilder::strictMode(&builder.settings_);
    std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
    Json::Value root;
    std::string errors;
    if (!reader->parse(json.data(), json.data() + json.size(), &root, &errors))
    {
        std::replace(errors.begin(), errors.end(), '\n', ' ');
        Fail("", "the scenario is not valid JSON: " + errors);
    }
    m_text = json;
    m_baseDir = std::filesystem::absolute(baseDir).lexically_normal().string();
    Parse(root);
    m_loaded = true;
}

void
P4Scenario::Parse(const Json::Value& root)
{
    Fields top(root, "", {"version",  "name",       "description", "seed",          "run",
                          "stop",     "static_arp", "requires",    "link_defaults", "topology",
                          "routing",  "switches",   "hosts",       "links",         "applications",
                          "streams",  "workloads",  "tcp",         "ecn",           "int",
                          "parallel", "output",     "expect"});
    const Json::Value& version = top.Get("version");
    if (!version.isIntegral() || !version.isUInt() || version.asUInt() != 0)
    {
        Fail("version", "this runner reads version 0 of the scenario format, not " + Kind(version));
    }
    m_name = top.String("name", "scenario");
    if (!std::regex_match(m_name, NAME_RE))
    {
        Fail("name",
             Quote(m_name) + " is not a name: letters, digits, \"_\", \".\" and \"-\", "
                             "starting with a letter");
    }
    if (top.Has("description"))
    {
        top.String("description");
    }
    m_seed = top.Uint("seed", UINT32_MAX, 1);
    if (m_seed == 0)
    {
        Fail("seed", "must be 1 or more");
    }
    m_run = top.Uint("run", UINT64_MAX, 1);
    m_stop = top.Duration("stop");
    if (!m_stop.IsStrictlyPositive())
    {
        Fail("stop", "must be after 0s");
    }
    m_staticArp = top.Bool("static_arp", true);

    if (top.Has("requires"))
    {
        Fields need(top.Get("requires"), "requires", {"p4sim"});
        if (need.Has("p4sim"))
        {
            std::string needed = need.String("p4sim");
            std::smatch m;
            if (!std::regex_match(needed, m, VERSION_RE))
            {
                Fail(need.Where("p4sim"),
                     "expected a version such as \"2.4\" or \"2.4.1\", got " + Quote(needed));
            }
#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
            uint32_t major = std::stoul(m[1].str());
            uint32_t minor = std::stoul(m[2].str());
            uint32_t patch = m[4].matched ? std::stoul(m[4].str()) : 0;
            if (!P4SIM_VERSION_AT_LEAST(major, minor, patch))
            {
                Fail(need.Where("p4sim"),
                     "the scenario needs P4sim " + needed + ", this is P4sim " +
                         P4SIM_VERSION_STRING);
            }
#else
            Fail(need.Where("p4sim"),
                 "the scenario needs P4sim " + needed +
                     "; this P4sim is older than its version header (ns3/p4sim-version.h)");
#endif
        }
    }

    if (top.Has("parallel"))
    {
        Fields parallel(top.Get("parallel"), "parallel", {"threads", "lookahead"});
        m_threads = parallel.Uint("threads", 1024, 0);
        if (parallel.Has("lookahead"))
        {
            m_lookahead = parallel.Duration("lookahead");
        }
        if (m_threads > 0 && !HasUnison())
        {
            Fail(parallel.Where("threads"),
                 "needs the multithreaded simulator of Unison for ns-3: an ns-3 of Unison "
                 "configured with --enable-mtp");
        }
    }

    if (top.Has("routing"))
    {
        m_routing = top.String("routing");
        if (m_routing != "ecmp" && m_routing != "single-path")
        {
            Fail("routing", "expected ecmp or single-path, got " + Quote(m_routing));
        }
    }
    m_routerProgram = top.Has("int") ? INT_PROGRAM : ROUTER_PROGRAM;

    // The network: as the scenario has it, or as its topology makes it
    Json::Value network(Json::objectValue);
    if (top.Has("topology"))
    {
        for (const char* key : {"switches", "hosts", "links"})
        {
            if (top.Has(key))
            {
                Fail(key, "the topology makes the switches, hosts and links; leave this key out");
            }
        }
        if (m_routing.empty())
        {
            m_routing = "ecmp";
        }
        network = ExpandTopology(top.Get("topology"));
        Json::StreamWriterBuilder writer;
        writer["indentation"] = "  ";
        m_network = Json::writeString(writer, network) + "\n";
    }
    else
    {
        for (const char* key : {"switches", "hosts", "links"})
        {
            network[key] = top.Get(key);
        }
    }
    if (!m_routing.empty() && !m_staticArp)
    {
        // The hosts would ask for the MAC addresses of their gateways, and the router drops ARP
        Fail("static_arp",
             "routing needs static_arp: true, as the program of routing drops ARP (" +
                 m_routerProgram + ")");
    }
    if (top.Has("ecn"))
    {
        Fields ecn(top.Get("ecn"), "ecn", {"threshold"});
        // The depth of a queue in v1model's enq_qdepth has 19 bits
        m_ecnThreshold = ecn.Uint("threshold", (1 << 19) - 1);
        if (m_ecnThreshold == 0)
        {
            Fail(ecn.Where("threshold"), "must be 1 or more");
        }
        if (m_routing.empty())
        {
            Fail("ecn",
                 "the program of routing marks the packets (" + m_routerProgram +
                     "): give routing or a topology");
        }
    }
    ParseSwitches(network["switches"]);
    ParseHosts(network["hosts"]);
    ParseLinks(network["links"],
               top.Has("link_defaults") ? top.Get("link_defaults")
                                        : Json::Value(Json::objectValue));
    if (top.Has("int"))
    {
        ParseInt(top.Get("int"));
    }
    if (!m_routing.empty())
    {
        ComputeRoutes();
    }
    ParseApplications(top.Has("applications") ? top.Get("applications")
                                              : Json::Value(Json::arrayValue));
    for (uint32_t a = 0; a < m_apps.size() && m_int.on; a++)
    {
        const Application& app = m_apps[a];
        if (app.to.empty() && app.protocol == "udp" && app.port == m_int.port &&
            app.host == m_hosts[m_int.collector].name)
        {
            Fail(Key(Item("applications", a), "port"),
                 "the INT collector on " + app.host + " gets its reports on UDP port " +
                     std::to_string(m_int.port) + " (int.port)");
        }
    }
    ParseStreams(top.Has("streams") ? top.Get("streams") : Json::Value(Json::arrayValue));
    ParseTcp(top.Has("tcp") ? top.Get("tcp") : Json::Value(Json::objectValue));
    ParseWorkloads(top.Has("workloads") ? top.Get("workloads") : Json::Value(Json::arrayValue));
    ParseOutput(top.Has("output") ? top.Get("output") : Json::Value(Json::objectValue));
    ParseExpect(top.Has("expect") ? top.Get("expect") : Json::Value(Json::arrayValue));
}

Json::Value
P4Scenario::ExpandTopology(const Json::Value& topology) const
{
    // The shapes and their keys
    static const std::map<std::string, std::vector<std::string>> SHAPES{
        {"line", {"switches", "hosts_per_switch"}},
        {"star", {"hosts"}},
        {"leaf-spine", {"spines", "leaves", "hosts_per_leaf"}},
        {"fat-tree", {"k"}},
    };
    if (!topology.isObject())
    {
        Fail("topology", "expected a mapping with the key type, got " + Kind(topology));
    }
    if (!topology.isMember("type"))
    {
        Fail("topology", "missing key \"type\": line, star, leaf-spine or fat-tree");
    }
    const Json::Value& typeValue = topology["type"];
    auto shape = SHAPES.end();
    if (typeValue.isString())
    {
        shape = SHAPES.find(typeValue.asString());
    }
    if (shape == SHAPES.end())
    {
        Fail("topology.type",
             "expected line, star, leaf-spine or fat-tree, got " + Kind(typeValue));
    }
    const std::string& type = shape->first;
    std::vector<std::string> keys{"type", "host_links", "switch_links", "switch_attributes"};
    keys.insert(keys.end(), shape->second.begin(), shape->second.end());
    Fields fields(topology, "topology", keys);
    auto number = [&fields](const std::string& key, uint64_t min, uint64_t max) {
        uint64_t value = fields.Uint(key, max);
        if (value < min)
        {
            Fail(fields.Where(key), "must be " + std::to_string(min) + " or more");
        }
        return uint32_t(value);
    };

    // The settings of the links and the attributes of the switches, checked here
    // so that a mistake names its place in the topology
    Json::Value hostLinks(Json::objectValue);
    Json::Value switchLinks(Json::objectValue);
    for (const auto& [key, settings] :
         {std::pair{"host_links", &hostLinks}, std::pair{"switch_links", &switchLinks}})
    {
        if (fields.Has(key))
        {
            Link unused;
            ReadLinkSettings(
                Fields(fields.Get(key), fields.Where(key), {"rate", "delay", "framing"}),
                &unused);
            *settings = fields.Get(key);
        }
    }
    Json::Value attributes(Json::objectValue);
    if (fields.Has("switch_attributes"))
    {
        SwitchAttributes(fields.Where("switch_attributes"), fields.Get("switch_attributes"));
        attributes = fields.Get("switch_attributes");
    }

    Json::Value switches(Json::arrayValue);
    Json::Value hosts(Json::arrayValue);
    Json::Value links(Json::arrayValue);
    auto addSwitch = [&](const std::string& name) {
        Json::Value sw(Json::objectValue);
        sw["name"] = name;
        if (!attributes.empty())
        {
            sw["attributes"] = attributes;
        }
        switches.append(sw);
    };
    auto addLink = [&](const std::string& from,
                       int64_t fromPort,
                       const std::string& to,
                       uint32_t toPort,
                       const Json::Value& settings) {
        Json::Value link = settings;
        link["from"] = from;
        if (fromPort >= 0)
        {
            link["from_port"] = Json::UInt64(fromPort);
        }
        link["to"] = to;
        link["to_port"] = toPort;
        links.append(link);
    };
    // The hosts of switch sw, in 10.a.b.0/24 with the gateway 10.a.b.1, on its
    // ports 0, 1, ...; their names count on over all switches
    auto addHosts = [&](uint32_t sw, uint32_t a, uint32_t b, uint32_t count) {
        std::string network = "10." + std::to_string(a) + "." + std::to_string(b) + ".";
        for (uint32_t j = 0; j < count; j++)
        {
            std::string name = "h" + std::to_string(hosts.size() + 1);
            Json::Value host(Json::objectValue);
            host["name"] = name;
            host["ip"] = network + std::to_string(j + 2) + "/24";
            host["gateway"]["ip"] = network + "1";
            host["gateway"]["mac"] = RouterMac(sw);
            hosts.append(host);
            addLink(name, -1, switches[sw]["name"].asString(), j, hostLinks);
        }
    };
    auto numbered = [](const std::string& prefix, uint32_t index) {
        return prefix + std::to_string(index + 1);
    };

    if (type == "star")
    {
        // s1 and its hosts h1, h2, ... in 10.0.1.0/24
        uint32_t count = number("hosts", 1, 253);
        addSwitch("s1");
        addHosts(0, 0, 1, count);
    }
    else if (type == "line")
    {
        // s1 - s2 - ...; the hosts of s<n> in 10.0.<n>.0/24 on its first ports, then
        // the link to the switch before it, then the link to the switch after it
        uint32_t count = number("switches", 1, 254);
        uint32_t each = fields.Has("hosts_per_switch") ? number("hosts_per_switch", 1, 253) : 1;
        for (uint32_t i = 0; i < count; i++)
        {
            addSwitch(numbered("s", i));
        }
        for (uint32_t i = 0; i < count; i++)
        {
            addHosts(i, 0, i + 1, each);
        }
        for (uint32_t i = 0; i + 1 < count; i++)
        {
            addLink(numbered("s", i),
                    each + (i > 0 ? 1 : 0),
                    numbered("s", i + 1),
                    each,
                    switchLinks);
        }
    }
    else if (type == "leaf-spine")
    {
        // Every leaf to every spine; the hosts of leaf<n> in 10.0.<n>.0/24 on its
        // first ports, then its spines in order; port n-1 of a spine to leaf<n>
        uint32_t spines = number("spines", 1, 254);
        uint32_t leaves = number("leaves", 1, 254);
        uint32_t each = number("hosts_per_leaf", 1, 253);
        for (uint32_t s = 0; s < spines; s++)
        {
            addSwitch(numbered("spine", s));
        }
        for (uint32_t l = 0; l < leaves; l++)
        {
            addSwitch(numbered("leaf", l));
        }
        for (uint32_t l = 0; l < leaves; l++)
        {
            addHosts(spines + l, 0, l + 1, each);
        }
        for (uint32_t l = 0; l < leaves; l++)
        {
            for (uint32_t s = 0; s < spines; s++)
            {
                addLink(numbered("leaf", l), each + s, numbered("spine", s), l, switchLinks);
            }
        }
    }
    else // fat-tree
    {
        // A k-ary fat tree (Al-Fares et al., 2008): k pods of k/2 edge and k/2
        // aggregation switches, (k/2)^2 core switches, k/2 hosts per edge switch.
        // Edge switch e of pod p (from 0): edge<p*k/2+e+1>, hosts in 10.p.e.0/24
        // on ports 0 to k/2-1, aggregation switch a of its pod on port k/2+a.
        // Aggregation switch a of pod p: agg<p*k/2+a+1>, edge switch e on port e,
        // core a*k/2+j on port k/2+j. Core switch c: core<c+1>, pod p on port p.
        uint32_t k = number("k", 2, 62);
        if (k % 2 != 0)
        {
            Fail(fields.Where("k"), "must be even, got " + std::to_string(k));
        }
        uint32_t half = k / 2;
        for (uint32_t c = 0; c < half * half; c++)
        {
            addSwitch(numbered("core", c));
        }
        for (uint32_t a = 0; a < k * half; a++)
        {
            addSwitch(numbered("agg", a));
        }
        for (uint32_t e = 0; e < k * half; e++)
        {
            addSwitch(numbered("edge", e));
        }
        uint32_t firstEdge = half * half + k * half;
        for (uint32_t p = 0; p < k; p++)
        {
            for (uint32_t e = 0; e < half; e++)
            {
                addHosts(firstEdge + p * half + e, p, e, half);
            }
        }
        for (uint32_t p = 0; p < k; p++)
        {
            for (uint32_t a = 0; a < half; a++)
            {
                for (uint32_t e = 0; e < half; e++)
                {
                    addLink(numbered("edge", p * half + e),
                            half + a,
                            numbered("agg", p * half + a),
                            e,
                            switchLinks);
                }
                for (uint32_t j = 0; j < half; j++)
                {
                    addLink(numbered("agg", p * half + a),
                            half + j,
                            numbered("core", a * half + j),
                            p,
                            switchLinks);
                }
            }
        }
    }

    Json::Value network(Json::objectValue);
    network["switches"] = switches;
    network["hosts"] = hosts;
    network["links"] = links;
    return network;
}

void
P4Scenario::ParseSwitches(const Json::Value& list)
{
    if (!list.isArray() || list.empty())
    {
        Fail("switches", "expected a list of switches, at least one, got " + Kind(list));
    }
    for (Json::ArrayIndex i = 0; i < list.size(); i++)
    {
        Fields fields(list[i],
                      Item("switches", i),
                      {"name", "arch", "program", "flow_table", "attributes"});
        Switch sw;
        sw.name = fields.String("name");
        if (!std::regex_match(sw.name, NAME_RE))
        {
            Fail(fields.Where("name"),
                 Quote(sw.name) + " is not a name: letters, digits, \"_\", \".\" and \"-\", "
                                  "starting with a letter");
        }
        if (FindSwitch(sw.name) >= 0)
        {
            Fail(fields.Where("name"), "another switch is named " + Quote(sw.name));
        }
        std::string arch = fields.String("arch", "v1model");
        auto known = std::find_if(ARCHITECTURES.begin(), ARCHITECTURES.end(), [&](const auto& a) {
            return a.first == arch;
        });
        if (known == ARCHITECTURES.end())
        {
            Fail(fields.Where("arch"),
                 "unknown architecture " + Quote(arch) + " (v1model, psa or pna)");
        }
        sw.arch = known->second;
        if (!m_routing.empty())
        {
            // routing fills the tables of its own program
            for (const char* key : {"program", "flow_table"})
            {
                if (fields.Has(key))
                {
                    Fail(fields.Where(key),
                         "routing fills the tables of its program (" + m_routerProgram +
                             "); leave program and flow_table out");
                }
            }
            if (sw.arch != P4SWITCH_ARCH_V1MODEL)
            {
                Fail(fields.Where("arch"), "the program of routing is a v1model program");
            }
            sw.program = ResolvePath("routing", m_routerProgram);
        }
        else
        {
            sw.program = ResolvePath(fields.Where("program"), fields.String("program"));
            if (fields.Has("flow_table"))
            {
                sw.flowTable = ResolvePath(fields.Where("flow_table"), fields.String("flow_table"));
            }
        }
        if (fields.Has("attributes"))
        {
            sw.attributes = SwitchAttributes(fields.Where("attributes"), fields.Get("attributes"));
        }
        m_switchByName[sw.name] = m_switches.size();
        m_switches.push_back(sw);
    }
}

void
P4Scenario::ParseHosts(const Json::Value& list)
{
    if (!list.isArray() || list.empty())
    {
        Fail("hosts", "expected a list of hosts, at least one, got " + Kind(list));
    }
    for (Json::ArrayIndex i = 0; i < list.size(); i++)
    {
        Json::Value entry = list[i];
        if (entry.isString())
        {
            Json::Value named(Json::objectValue);
            named["name"] = entry;
            entry = named;
        }
        Fields fields(entry, Item("hosts", i), {"name", "ip", "mac", "gateway"});
        Host host;
        host.name = fields.String("name");
        if (!std::regex_match(host.name, NAME_RE))
        {
            Fail(fields.Where("name"),
                 Quote(host.name) + " is not a name: letters, digits, \"_\", \".\" and \"-\", "
                                    "starting with a letter");
        }
        if (FindSwitch(host.name) >= 0 || FindHost(host.name) >= 0)
        {
            Fail(fields.Where("name"), "another switch or host is named " + Quote(host.name));
        }

        // Its address: 10.0.0.<i+1>/24 by default
        std::string ip;
        if (fields.Has("ip"))
        {
            ip = fields.String("ip");
        }
        else if (i < 254)
        {
            ip = "10.0.0." + std::to_string(i + 1) + "/24";
        }
        else
        {
            Fail(fields.Where(),
                 "missing key \"ip\": only the first 254 hosts have a default address");
        }
        size_t slash = ip.find('/');
        if (slash == std::string::npos)
        {
            Fail(fields.Where("ip"),
                 "expected an address with the length of its prefix, such as \"10.0.0.1/24\", "
                 "got " +
                     Quote(ip));
        }
        host.ip = ip.substr(0, slash);
        uint32_t address = ParseIpv4(fields.Where("ip"), host.ip);
        std::string prefix = ip.substr(slash + 1);
        if (prefix.empty() || prefix.size() > 2 ||
            !std::all_of(prefix.begin(), prefix.end(), ::isdigit) || std::stoul(prefix) < 1 ||
            std::stoul(prefix) > 32)
        {
            Fail(fields.Where("ip"), "the length of the prefix must be 1 to 32, got " + Quote(ip));
        }
        host.prefix = std::stoul(prefix);
        uint32_t mask = PrefixMask(host.prefix);
        if (host.prefix < 31 && ((address & ~mask) == 0 || (address & ~mask) == ~mask))
        {
            Fail(fields.Where("ip"),
                 host.ip + " is the network or broadcast address of " + Quote(ip));
        }

        host.mac =
            fields.Has("mac") ? MacText(fields.Where("mac"), fields.Get("mac")) : DefaultMac(i);
        if (fields.Has("gateway"))
        {
            Fields gateway(fields.Get("gateway"), fields.Where("gateway"), {"ip", "mac"});
            host.gateway = gateway.String("ip");
            uint32_t gw = ParseIpv4(gateway.Where("ip"), host.gateway);
            if ((gw & mask) != (address & mask) || gw == address)
            {
                Fail(gateway.Where("ip"),
                     host.gateway + " is not another address in the network of the host (" + ip +
                         ")");
            }
            host.gatewayMac = MacText(gateway.Where("mac"), gateway.Get("mac"));
        }
        for (const auto& other : m_hosts)
        {
            if (other.ip == host.ip)
            {
                Fail(fields.Where("ip"),
                     "host " + other.name + " has the address " + host.ip + " too");
            }
            if (other.mac == host.mac)
            {
                Fail(fields.Where("mac"),
                     "host " + other.name + " has the MAC address " + host.mac + " too");
            }
        }
        m_hostByName[host.name] = m_hosts.size();
        m_hosts.push_back(host);
    }
}

void
P4Scenario::ParseLinks(const Json::Value& list, const Json::Value& defaults)
{
    // SwitchedEthernetChannel's own defaults, then link_defaults
    Link base;
    base.rate = "10Gbps";
    base.delay = "0s";
    base.framing = "None";
    ReadLinkSettings(Fields(defaults, "link_defaults", {"rate", "delay", "framing"}), &base);

    if (!list.isArray() || list.empty())
    {
        Fail("links", "expected a list of links, at least one, got " + Kind(list));
    }
    std::vector<std::map<uint64_t, uint32_t>> ports(m_switches.size()); // port => link
    std::vector<int64_t> hostLink(m_hosts.size(), -1);
    for (Json::ArrayIndex i = 0; i < list.size(); i++)
    {
        Fields fields(list[i],
                      Item("links", i),
                      {"from", "to", "from_port", "to_port", "rate", "delay", "framing"});
        Link link = base;
        ReadLinkSettings(fields, &link);
        link.from = fields.String("from");
        link.to = fields.String("to");
        for (const std::string end : {"from", "to"})
        {
            const std::string& name = end == "from" ? link.from : link.to;
            if (FindSwitch(name) < 0 && FindHost(name) < 0)
            {
                Fail(fields.Where(end), "no switch or host named " + Quote(name));
            }
        }
        if (link.from == link.to)
        {
            Fail(fields.Where(), "both ends are " + link.from);
        }
        if (FindHost(link.from) >= 0 && FindHost(link.to) >= 0)
        {
            Fail(fields.Where(),
                 "a link between two hosts, " + link.from + " and " + link.to +
                     "; hosts connect to switches");
        }
        for (const std::string end : {"from", "to"})
        {
            const std::string& name = end == "from" ? link.from : link.to;
            int64_t& port = end == "from" ? link.fromPort : link.toPort;
            std::string portKey = end + "_port";
            int host = FindHost(name);
            if (host >= 0)
            {
                if (fields.Has(portKey))
                {
                    Fail(fields.Where(portKey), "only a switch has ports; " + name + " is a host");
                }
                if (hostLink[host] >= 0)
                {
                    Fail(fields.Where(end),
                         "host " + name + " is on " + Item("links", hostLink[host]) +
                             " already; a host has one link");
                }
                hostLink[host] = i;
            }
            else if (fields.Has(portKey))
            {
                port = fields.Uint(portKey, 65535);
                auto& used = ports[FindSwitch(name)];
                if (used.count(port))
                {
                    Fail(fields.Where(portKey),
                         "port " + std::to_string(port) + " of " + name + " is on " +
                             Item("links", used[port]) + " already");
                }
                used[port] = i;
            }
        }
        m_links.push_back(link);
    }

    // The ports that the links do not name: the lowest free ones, in the order of the links
    for (uint32_t i = 0; i < m_links.size(); i++)
    {
        for (int64_t* port : {&m_links[i].fromPort, &m_links[i].toPort})
        {
            const std::string& name =
                port == &m_links[i].fromPort ? m_links[i].from : m_links[i].to;
            int sw = FindSwitch(name);
            if (sw < 0 || *port >= 0)
            {
                continue;
            }
            uint64_t next = 0;
            while (ports[sw].count(next))
            {
                next++;
            }
            *port = next;
            ports[sw][next] = i;
        }
    }
    for (uint32_t s = 0; s < m_switches.size(); s++)
    {
        if (ports[s].empty())
        {
            Fail(Item("switches", s), "switch " + m_switches[s].name + " has no link");
        }
        uint64_t last = ports[s].rbegin()->first;
        if (last + 1 != ports[s].size())
        {
            std::vector<std::string> used;
            uint64_t gap = 0;
            for (const auto& [port, link] : ports[s])
            {
                used.push_back(std::to_string(port));
            }
            while (ports[s].count(gap))
            {
                gap++;
            }
            Fail(Item("switches", s),
                 "switch " + m_switches[s].name + " has no link on port " + std::to_string(gap) +
                     ": the ports of a switch are numbered from 0 without gaps (links on ports " +
                     Join(used) + ")");
        }
        m_switches[s].ports = ports[s].size();
    }
    for (uint32_t h = 0; h < m_hosts.size(); h++)
    {
        if (hostLink[h] < 0)
        {
            Fail(Item("hosts", h), "host " + m_hosts[h].name + " has no link");
        }
        m_hosts[h].link = hostLink[h];
    }
}

void
P4Scenario::ParseApplications(const Json::Value& list)
{
    if (!list.isArray())
    {
        Fail("applications", "expected a list of applications, got " + Kind(list));
    }
    std::vector<std::string> types;
    for (const auto& [type, keys] : APPLICATIONS)
    {
        types.push_back(type);
    }
    for (Json::ArrayIndex i = 0; i < list.size(); i++)
    {
        std::string where = Item("applications", i);
        const Json::Value& entry = list[i];
        if (!entry.isObject())
        {
            Fail(where, "expected a mapping, got " + Kind(entry));
        }
        if (!entry.isMember("type") || !entry["type"].isString())
        {
            Fail(Key(where, "type"), "expected the type of the application: " + Join(types));
        }
        Application app;
        app.type = entry["type"].asString();
        auto known = std::find_if(APPLICATIONS.begin(), APPLICATIONS.end(), [&](const auto& a) {
            return a.first == app.type;
        });
        if (known == APPLICATIONS.end())
        {
            Fail(Key(where, "type"), "unknown type " + Quote(app.type) + " (" + Join(types) + ")");
        }
        const std::vector<std::string>& keys = known->second;
        Fields fields(entry, where, keys);
        auto may = [&keys](const std::string& key) {
            return std::find(keys.begin(), keys.end(), key) != keys.end();
        };

        app.host = fields.String("host");
        if (FindHost(app.host) < 0)
        {
            Fail(fields.Where("host"),
                 FindSwitch(app.host) >= 0 ? app.host + " is a switch; applications run on hosts"
                                           : "no host named " + Quote(app.host));
        }
        if (may("to"))
        {
            app.to = fields.String("to");
            if (FindHost(app.to) < 0)
            {
                Fail(fields.Where("to"), "no host named " + Quote(app.to));
            }
            if (app.to == app.host)
            {
                Fail(fields.Where("to"), "the application sends to its own host");
            }
        }
        app.port = fields.Uint("port", 65535);
        if (app.port == 0)
        {
            Fail(fields.Where("port"), "must be 1 to 65535");
        }
        app.protocol = app.type == "bulk-send" ? "tcp" : "udp";
        if (may("protocol"))
        {
            app.protocol = fields.String("protocol", "udp");
            if (app.protocol != "udp" && app.protocol != "tcp")
            {
                Fail(fields.Where("protocol"), "expected udp or tcp, got " + Quote(app.protocol));
            }
        }
        app.start = fields.Has("start") ? fields.Duration("start") : Time(0);
        app.stop = fields.Has("stop") ? fields.Duration("stop") : m_stop;
        if (app.start >= m_stop)
        {
            Fail(fields.Where("start"),
                 "the simulation stops before, at " + Seconds17(m_stop) + "s");
        }
        if (app.stop <= app.start)
        {
            Fail(fields.Where("stop"), "the application stops before it starts");
        }

        if (fields.Has("packets"))
        {
            app.attributes.emplace_back("MaxPackets",
                                        std::to_string(fields.Uint("packets", UINT32_MAX)));
        }
        if (fields.Has("interval"))
        {
            if (!fields.Duration("interval").IsStrictlyPositive())
            {
                Fail(fields.Where("interval"), "must be above 0");
            }
            app.attributes.emplace_back("Interval", fields.String("interval"));
        }
        if (fields.Has("size"))
        {
            uint64_t min = app.type == "udp-client" ? 12 : (app.type == "udp-echo-client" ? 0 : 1);
            uint64_t max = app.protocol == "udp" ? 65507 : UINT32_MAX;
            uint64_t size = fields.Uint("size", max);
            if (size < min)
            {
                Fail(fields.Where("size"),
                     "must be " + std::to_string(min) + " or more" +
                         (app.type == "udp-client" ? " (its sequence number and time stamp)" : ""));
            }
            app.attributes.emplace_back(app.type == "bulk-send" ? "SendSize" : "PacketSize",
                                        std::to_string(size));
        }
        if (may("rate"))
        {
            const Json::Value& rate = fields.Get("rate");
            if (!rate.isString() || !std::regex_match(rate.asString(), RATE_RE) ||
                DataRate(rate.asString()).GetBitRate() == 0)
            {
                Fail(fields.Where("rate"),
                     "expected a rate above 0, such as \"10Mbps\", got " + Kind(rate));
            }
            app.attributes.emplace_back("DataRate", rate.asString());
        }
        if (fields.Has("bytes"))
        {
            app.attributes.emplace_back("MaxBytes",
                                        std::to_string(fields.Uint("bytes", UINT64_MAX)));
        }
        if (app.type == "onoff")
        {
            // Always on, unless on_time and off_time say otherwise
            Time on = fields.Has("on_time") ? fields.Duration("on_time") : ns3::Seconds(1e6);
            Time off = fields.Has("off_time") ? fields.Duration("off_time") : Time(0);
            if (!on.IsStrictlyPositive())
            {
                Fail(fields.Where("on_time"), "must be above 0");
            }
            app.attributes.emplace_back("OnTime",
                                        "ns3::ConstantRandomVariable[Constant=" + Seconds17(on) +
                                            "]");
            app.attributes.emplace_back("OffTime",
                                        "ns3::ConstantRandomVariable[Constant=" + Seconds17(off) +
                                            "]");
        }
        m_apps.push_back(app);
    }
}

void
P4Scenario::ParseOutput(const Json::Value& output)
{
    Fields fields(output,
                  "output",
                  {"dir", "pcap", "flows", "queues", "queue_depth", "counters", "registers"});
    if (!m_outputDirSet)
    {
        m_outputDir = fields.String("dir", "p4sim-results/" + m_name);
        if (m_outputDir.empty())
        {
            Fail(fields.Where("dir"), "expected a folder");
        }
    }
    if (fields.Has("pcap"))
    {
        const Json::Value& pcap = fields.Get("pcap");
        if (pcap.isBool())
        {
            for (const auto& host : m_hosts)
            {
                if (pcap.asBool())
                {
                    m_pcapHosts.push_back(host.name);
                }
            }
        }
        else if (pcap.isArray())
        {
            for (Json::ArrayIndex i = 0; i < pcap.size(); i++)
            {
                std::string where = Item(fields.Where("pcap"), i);
                if (!pcap[i].isString() || FindHost(pcap[i].asString()) < 0)
                {
                    Fail(where, "expected the name of a host, got " + Kind(pcap[i]));
                }
                if (std::find(m_pcapHosts.begin(), m_pcapHosts.end(), pcap[i].asString()) !=
                    m_pcapHosts.end())
                {
                    Fail(where, pcap[i].asString() + " is in the list already");
                }
                m_pcapHosts.push_back(pcap[i].asString());
            }
        }
        else
        {
            Fail(fields.Where("pcap"),
                 "expected true, false or a list of hosts, got " + Kind(pcap));
        }
    }
    m_flows = fields.Bool("flows", m_threads == 0);
    if (m_flows && m_threads > 0)
    {
        Fail(fields.Where("flows"),
             "flows.csv matches packets of all hosts in one table, which threads would share; "
             "set it to false with parallel.threads");
    }
    m_queues = fields.Bool("queues", false);
    if (m_queues && !HasQueueTraces())
    {
        Fail(fields.Where("queues"),
             "this P4sim has no queue traces (QueueEnqueue, QueueDequeue and QueueDrop of "
             "P4SwitchNetDevice)");
    }
    if (fields.Has("queue_depth"))
    {
        m_queueDepth = ParseSampling(fields.Where("queue_depth"), fields.Get("queue_depth"), "");
        if (!HasQueueTraces())
        {
            Fail(fields.Where("queue_depth"),
                 "this P4sim has no queue traces (QueueEnqueue, QueueDequeue and QueueDrop of "
                 "P4SwitchNetDevice)");
        }
    }
    if (fields.Has("counters"))
    {
        m_counters = ParseSampling(fields.Where("counters"), fields.Get("counters"), "counter");
    }
    if (fields.Has("registers"))
    {
        m_registers = ParseSampling(fields.Where("registers"), fields.Get("registers"), "register");
    }
}

P4Scenario::Sampling
P4Scenario::ParseSampling(const std::string& where,
                          const Json::Value& value,
                          const std::string& kind) const
{
    Sampling sampling;
    Fields fields(value,
                  where,
                  kind.empty() ? std::vector<std::string>{"every", "switches"}
                               : std::vector<std::string>{"every", "switches", "names"});
    sampling.every = fields.Duration("every");
    if (!sampling.every.IsStrictlyPositive())
    {
        Fail(fields.Where("every"), "must be longer than 0s");
    }
    if (fields.Has("switches"))
    {
        const Json::Value& list = fields.Get("switches");
        if (!list.isArray() || list.empty())
        {
            Fail(fields.Where("switches"),
                 "expected a list of one or more switches, got " +
                     (list.isArray() ? std::string("an empty list") : Kind(list)));
        }
        for (Json::ArrayIndex i = 0; i < list.size(); i++)
        {
            std::string item = Item(fields.Where("switches"), i);
            int sw = list[i].isString() ? FindSwitch(list[i].asString()) : -1;
            if (sw < 0)
            {
                Fail(item, "expected the name of a switch, got " + Kind(list[i]));
            }
            if (std::find(sampling.switches.begin(), sampling.switches.end(), uint32_t(sw)) !=
                sampling.switches.end())
            {
                Fail(item, list[i].asString() + " is in the list already");
            }
            sampling.switches.push_back(sw);
        }
    }
    else
    {
        for (uint32_t s = 0; s < m_switches.size(); s++)
        {
            sampling.switches.push_back(s);
        }
    }
    if (kind.empty())
    {
        return sampling;
    }

    // names: a counter or register, or {name, index} with an index or {min, max}
    const Json::Value& names = fields.Get("names");
    if (!names.isArray() || names.empty())
    {
        Fail(fields.Where("names"),
             "expected a list of one or more " + kind + "s, got " +
                 (names.isArray() ? std::string("an empty list") : Kind(names)));
    }
    std::map<std::string, std::vector<ProgramArray>> programs; // by path
    for (uint32_t sw : sampling.switches)
    {
        const Switch& s = m_switches[sw];
        auto [program, added] = programs.try_emplace(s.program);
        if (added)
        {
            program->second = ProgramArrays(fields.Where("names"), s.program, kind);
        }
        std::vector<P4SwitchSampler::Array> arrays;
        for (Json::ArrayIndex i = 0; i < names.size(); i++)
        {
            std::string item = Item(fields.Where("names"), i);
            std::string name;
            const Json::Value* index = nullptr;
            if (names[i].isString())
            {
                name = names[i].asString();
            }
            else if (names[i].isObject())
            {
                Fields entry(names[i], item, {"name", "index"});
                name = entry.String("name");
                if (entry.Has("index"))
                {
                    index = &entry.Get("index");
                }
                item = entry.Where("name");
            }
            else
            {
                Fail(item,
                     "expected the name of a " + kind + ", or {name, index}, got " +
                         Kind(names[i]));
            }
            // The full name, or the end of one after a dot, as "port_tx" for
            // "MyEgress.port_tx"
            std::vector<const ProgramArray*> found;
            std::vector<std::string> known;
            for (const auto& array : program->second)
            {
                known.push_back(array.name);
                if (array.name == name)
                {
                    found = {&array};
                    break;
                }
                if (array.name.size() > name.size() &&
                    array.name.compare(array.name.size() - name.size(), name.size(), name) == 0 &&
                    array.name[array.name.size() - name.size() - 1] == '.')
                {
                    found.push_back(&array);
                }
            }
            if (found.size() != 1)
            {
                std::string their =
                    known.empty() ? "it has none" : "its " + kind + "s: " + Join(known);
                Fail(item,
                     "the program of switch " + s.name + " has " +
                         (found.empty() ? "no " + kind + " " + Quote(name)
                                        : "more than one " + kind + " " + Quote(name)) +
                         " (" + their + ")");
            }
            const ProgramArray& array = *found[0];
            if (array.direct)
            {
                Fail(item,
                     array.name + " is a direct counter: it counts the entries of a table and "
                                  "has no indexes to read");
            }
            if (array.size == 0)
            {
                Fail(item, array.name + " has no indexes");
            }
            P4SwitchSampler::Array read{array.name, 0, array.size - 1};
            if (index != nullptr)
            {
                std::string at = Item(fields.Where("names"), i) + ".index";
                if (index->isUInt64())
                {
                    read.first = read.last = index->asUInt64();
                }
                else if (index->isObject())
                {
                    Fields range(*index, at, {"min", "max"});
                    read.first = range.Uint("min", UINT64_MAX, 0);
                    read.last = range.Uint("max", UINT64_MAX, array.size - 1);
                    if (read.first > read.last)
                    {
                        Fail(at, "min is above max");
                    }
                }
                else
                {
                    Fail(at, "expected an index, or {min, max}, got " + Kind(*index));
                }
                if (read.last >= array.size)
                {
                    Fail(at,
                         "index " + std::to_string(read.last) + " is beyond " + array.name +
                             " of switch " + s.name + ", which has " + std::to_string(array.size) +
                             " (0 to " + std::to_string(array.size - 1) + ")");
                }
            }
            arrays.push_back(read);
        }
        sampling.arrays.push_back(arrays);
    }
    return sampling;
}

void
P4Scenario::ParseExpect(const Json::Value& list)
{
    if (!list.isArray())
    {
        Fail("expect", "expected a list of checks, got " + Kind(list));
    }
    // A number or a text, or {min, max} for a range where \p range allows it
    auto parseValue = [](const std::string& where,
                         const std::string& column,
                         const Json::Value& value,
                         bool text,
                         bool range,
                         const std::string& expected) {
        ExpectValue result;
        result.column = column;
        if (text && value.isString())
        {
            result.isText = true;
            result.text = value.asString();
        }
        else if (value.isNumeric())
        {
            result.min = result.max = value.asDouble();
            result.hasMin = result.hasMax = true;
            result.text = NumberText(result.min);
        }
        else if (range && value.isObject())
        {
            Fields bounds(value, where, {"min", "max"});
            for (const char* key : {"min", "max"})
            {
                if (bounds.Has(key) && !bounds.Get(key).isNumeric())
                {
                    Fail(bounds.Where(key), "expected a number, got " + Kind(bounds.Get(key)));
                }
            }
            result.hasMin = bounds.Has("min");
            result.hasMax = bounds.Has("max");
            if (!result.hasMin && !result.hasMax)
            {
                Fail(where, "give min, max or both");
            }
            result.min = result.hasMin ? bounds.Get("min").asDouble() : 0;
            result.max = result.hasMax ? bounds.Get("max").asDouble() : 0;
            if (result.hasMin && result.hasMax && result.min > result.max)
            {
                Fail(where, "min is above max");
            }
            result.text = result.hasMin && result.hasMax ? "between " + NumberText(result.min) +
                                                               " and " + NumberText(result.max)
                          : result.hasMin ? "at least " + NumberText(result.min)
                                          : "at most " + NumberText(result.max);
        }
        else
        {
            Fail(where, "expected " + expected + ", got " + Kind(value));
        }
        return result;
    };

    for (Json::ArrayIndex i = 0; i < list.size(); i++)
    {
        std::string where = Item("expect", i);
        const Json::Value& item = list[i];
        if (!item.isObject())
        {
            Fail(where, "expected a mapping, got " + Kind(item));
        }
        if (!item.isMember("in"))
        {
            Fail(where, "missing key \"in\": " + RESULT_FILES);
        }
        const Json::Value& in = item["in"];
        auto file = in.isString() ? RESULT_COLUMNS.find(in.asString()) : RESULT_COLUMNS.end();
        if (file == RESULT_COLUMNS.end())
        {
            Fail(Key(where, "in"), "expected " + RESULT_FILES + ", got " + Kind(in));
        }
        // The file must be written
        if (file->first == "flows" && !m_flows)
        {
            Fail(Key(where, "in"), "flows.csv is not written: output.flows is false");
        }
        if (file->first == "streams" && m_streams.empty())
        {
            Fail(Key(where, "in"), "streams.csv is written only for streams");
        }
        if (file->first == "queues" && !m_queues)
        {
            Fail(Key(where, "in"), "queues.csv is written only with output.queues: true");
        }
        if (file->first == "fct" && m_workloads.empty())
        {
            Fail(Key(where, "in"), "fct.csv is written only for workloads");
        }
        if (file->first == "int" && !m_int.on)
        {
            Fail(Key(where, "in"), "int.csv is written only with int");
        }
        for (const auto& [name, sampling] : {std::pair{"queue_depth", &m_queueDepth},
                                             std::pair{"counters", &m_counters},
                                             std::pair{"registers", &m_registers}})
        {
            if (file->first == name && !sampling->every.IsStrictlyPositive())
            {
                Fail(Key(where, "in"),
                     file->first + ".csv is written only with output." + file->first);
            }
        }
        std::vector<std::string> columns = SplitCsv(file->second);
        auto isColumn = [&columns](const std::string& name) {
            return std::find(columns.begin(), columns.end(), name) != columns.end();
        };

        Expect expect;
        expect.file = file->first;
        expect.what = where + " " + file->first + ".csv";
        if (item.isMember("where"))
        {
            std::string at = Key(where, "where");
            const Json::Value& select = item["where"];
            if (!select.isObject())
            {
                Fail(at, "expected a mapping of columns and their values, got " + Kind(select));
            }
            if (select.empty())
            {
                Fail(at, "give a column and its value, or leave where out for all rows");
            }
            std::vector<std::string> parts;
            for (const auto& column : select.getMemberNames())
            {
                if (!isColumn(column))
                {
                    Fail(at,
                         file->first + ".csv has no column " + Quote(column) + " (" +
                             Join(columns) + ")");
                }
                const Json::Value& value = select[column];
                expect.select.push_back(parseValue(Key(at, column),
                                                   column,
                                                   value,
                                                   true,
                                                   true,
                                                   "a number, a text, or {min, max}"));
                parts.push_back(column + (value.isObject() ? " " : " = ") +
                                expect.select.back().text);
            }
            expect.what += " where " + Join(parts);
        }
        if (item.isMember("rows"))
        {
            expect.checks.push_back(parseValue(Key(where, "rows"),
                                               "",
                                               item["rows"],
                                               false,
                                               true,
                                               "a number, or {min, max}"));
        }
        for (const auto& key : item.getMemberNames())
        {
            if (key == "in" || key == "where" || key == "rows")
            {
                continue;
            }
            if (!isColumn(key))
            {
                Fail(where,
                     "unknown key " + Quote(key) + ": expected in, where, rows, or a column of " +
                         file->first + ".csv (" + Join(columns) + ")");
            }
            const Json::Value& value = item[key];
            const std::string at = Key(where, key);
            if (!value.isObject())
            {
                expect.checks.push_back(
                    parseValue(at, key, value, true, true, "a number, a text, or {min, max}"));
                continue;
            }
            // A mapping: min and max for each row, and values of the column over the rows
            static const std::regex PERCENTILE_RE("^p([0-9]+(\\.[0-9]+)?)$");
            if (value.empty())
            {
                Fail(at, "give min, max, mean, median, sum or a percentile such as p99");
            }
            Json::Value range(Json::objectValue);
            for (const auto& name : value.getMemberNames())
            {
                std::smatch match;
                ExpectValue over;
                if (name == "min" || name == "max")
                {
                    range[name] = value[name];
                    continue;
                }
                if (name == "mean" || name == "sum" || name == "median")
                {
                    over.percentile = name == "median" ? 50 : 0;
                }
                else if (std::regex_match(name, match, PERCENTILE_RE))
                {
                    over.percentile = std::stod(match[1].str());
                    if (over.percentile <= 0 || over.percentile >= 100)
                    {
                        Fail(Key(at, name), "a percentile p<N> has N above 0 and below 100");
                    }
                }
                else
                {
                    Fail(at,
                         "unknown key " + Quote(name) +
                             ": expected min and max for each row, or mean, median, sum or a "
                             "percentile such as p99 of the column");
                }
                ExpectValue parsed = parseValue(Key(at, name),
                                                key,
                                                value[name],
                                                false,
                                                true,
                                                "a number, or {min, max}");
                parsed.aggregate = name;
                parsed.percentile = over.percentile;
                expect.checks.push_back(parsed);
            }
            if (!range.empty())
            {
                expect.checks.push_back(
                    parseValue(at, key, range, false, true, "a number, or {min, max}"));
            }
        }
        if (expect.checks.empty())
        {
            Fail(where, "nothing to check: give rows, or a column of " + file->first + ".csv");
        }
        m_expects.push_back(expect);
    }
}

void
P4Scenario::ComputeRoutes()
{
    const uint32_t count = m_switches.size();

    // The neighbours of each switch, by port, and its hosts
    struct Hop
    {
        int64_t port;      ///< the port of the switch
        uint32_t neighbor; ///< the switch at the other end

        bool operator<(const Hop& other) const
        {
            return std::tie(port, neighbor) < std::tie(other.port, other.neighbor);
        }
    };

    std::vector<std::vector<Hop>> hops(count);
    std::vector<std::vector<std::pair<uint32_t, int64_t>>> local(count); // host, port
    std::vector<uint32_t> switchOf(m_hosts.size());
    for (const auto& link : m_links)
    {
        int from = FindSwitch(link.from);
        int to = FindSwitch(link.to);
        if (from >= 0 && to >= 0)
        {
            hops[from].push_back({link.fromPort, uint32_t(to)});
            hops[to].push_back({link.toPort, uint32_t(from)});
        }
        else
        {
            uint32_t sw = from >= 0 ? from : to;
            uint32_t host = FindHost(from >= 0 ? link.to : link.from);
            local[sw].push_back({host, from >= 0 ? link.fromPort : link.toPort});
            switchOf[host] = sw;
        }
    }
    for (uint32_t s = 0; s < count; s++)
    {
        std::sort(hops[s].begin(), hops[s].end());
        m_switches[s].routerMac = RouterMac(s);
    }

    // The prefixes of the hosts of each switch: the network of a host where no
    // host of another switch is, else the address of the host
    std::vector<uint32_t> addresses;
    for (const auto& host : m_hosts)
    {
        addresses.push_back(ParseIpv4("", host.ip));
    }
    std::vector<std::set<std::pair<uint32_t, uint32_t>>> prefixes(count); // address, length
    for (uint32_t h = 0; h < m_hosts.size(); h++)
    {
        uint32_t mask = PrefixMask(m_hosts[h].prefix);
        bool alone = true;
        for (uint32_t other = 0; other < m_hosts.size() && alone; other++)
        {
            alone = switchOf[other] == switchOf[h] ||
                    (addresses[other] & mask) != (addresses[h] & mask);
        }
        prefixes[switchOf[h]].insert(alone ? std::pair{addresses[h] & mask, m_hosts[h].prefix}
                                           : std::pair{addresses[h], 32U});
    }

    std::vector<std::string> nhops(count);  // ecmp_nhop entries
    std::vector<std::string> routes(count); // ipv4_lpm entries
    std::vector<std::map<std::vector<Hop>, uint32_t>> groups(count);
    // Key int: the port of each switch towards the collector, and the MAC address behind it
    std::vector<std::pair<int64_t, std::string>> towards(count);
    auto forward = [this](uint32_t s, const std::string& dstMac, int64_t port) {
        return m_switches[s].routerMac + " " + dstMac + " " + std::to_string(port) + "\n";
    };

    // The hosts of each switch, on their ports
    for (uint32_t s = 0; s < count; s++)
    {
        for (const auto& [host, port] : local[s])
        {
            routes[s] += "table_add ipv4_lpm forward " + m_hosts[host].ip + "/32 => " +
                         forward(s, m_hosts[host].mac, port);
        }
    }

    // The hosts of the other switches: along the shortest paths, by hops
    for (uint32_t d = 0; d < count; d++)
    {
        if (prefixes[d].empty())
        {
            continue;
        }
        std::vector<uint32_t> distance(count, UINT32_MAX);
        std::deque<uint32_t> queue{d};
        distance[d] = 0;
        while (!queue.empty())
        {
            uint32_t s = queue.front();
            queue.pop_front();
            for (const auto& hop : hops[s])
            {
                if (distance[hop.neighbor] == UINT32_MAX)
                {
                    distance[hop.neighbor] = distance[s] + 1;
                    queue.push_back(hop.neighbor);
                }
            }
        }
        for (uint32_t s = 0; s < count; s++)
        {
            if (s == d)
            {
                continue;
            }
            if (distance[s] == UINT32_MAX)
            {
                Fail("routing",
                     "switch " + m_switches[s].name + " has no path to switch " +
                         m_switches[d].name + " and its hosts");
            }
            std::vector<Hop> next;
            for (const auto& hop : hops[s])
            {
                if (distance[hop.neighbor] + 1 == distance[s])
                {
                    next.push_back(hop);
                }
            }
            if (m_int.on && d == switchOf[m_int.collector])
            {
                // The reports take one path, as single-path would
                const Hop& hop = next[d % next.size()];
                towards[s] = {hop.port, m_switches[hop.neighbor].routerMac};
            }
            // The action of the prefixes of d at s, and its parameters
            std::string action;
            std::string parameters;
            if (next.size() == 1 || m_routing == "single-path")
            {
                // One next hop; with single-path, the destinations take turns
                const Hop& hop = next[d % next.size()];
                action = "forward";
                parameters = forward(s, m_switches[hop.neighbor].routerMac, hop.port);
            }
            else
            {
                auto [group, added] = groups[s].try_emplace(next, uint32_t(groups[s].size() + 1));
                const auto slots = EcmpSlots(s, group->second, next.size());
                if (added)
                {
                    for (uint32_t slot = 0; slot < slots.size(); slot++)
                    {
                        const Hop& hop = next[slots[slot]];
                        nhops[s] += "table_add ecmp_nhop forward " +
                                    std::to_string(group->second) + " " + std::to_string(slot) +
                                    " => " +
                                    forward(s, m_switches[hop.neighbor].routerMac, hop.port);
                    }
                }
                action = "ecmp_select";
                parameters =
                    std::to_string(group->second) + " " + std::to_string(slots.size()) + "\n";
            }
            for (const auto& [address, length] : prefixes[d])
            {
                routes[s] += "table_add ipv4_lpm " + action + " " + Ipv4Text(address) + "/" +
                             std::to_string(length) + " => " + parameters;
            }
        }
    }

    // Key ecn: the program marks ECN-capable packets from this depth of a queue on
    std::string ecn;
    if (m_ecnThreshold > 0)
    {
        ecn = "table_set_default ecn_threshold set_ecn_threshold " +
              std::to_string(m_ecnThreshold) + "\n";
    }
    // Key int: the switch IDs, the report to the collector, the sinks at the ports
    // of the hosts and the flows to watch at the switches of their senders
    std::vector<std::string> telemetry(count);
    if (m_int.on)
    {
        const Host& collector = m_hosts[m_int.collector];
        for (const auto& [host, port] : local[switchOf[m_int.collector]])
        {
            if (host == m_int.collector)
            {
                towards[switchOf[m_int.collector]] = {port, collector.mac};
            }
        }
        for (uint32_t s = 0; s < count; s++)
        {
            telemetry[s] = "table_set_default int_switch_id set_switch_id " +
                           std::to_string(s + 1) + "\nmirroring_add 1 " +
                           std::to_string(towards[s].first) +
                           "\ntable_set_default int_report send_int_report " +
                           m_switches[s].routerMac + " " + towards[s].second + " 0.0.0.0 " +
                           collector.ip + " " + std::to_string(m_int.port) + "\n";
            for (const auto& [host, port] : local[s])
            {
                telemetry[s] +=
                    "table_add int_sink_ports int_sink " + std::to_string(port) + " => 1\n";
            }
        }
        for (const auto& flow : m_int.flows)
        {
            const uint32_t s = switchOf[flow.from];
            for (const auto& [host, port] : local[s])
            {
                if (host == flow.from)
                {
                    telemetry[s] += "table_add int_watchlist int_source " + std::to_string(port) +
                                    " " + m_hosts[flow.from].ip + " " + m_hosts[flow.to].ip + " " +
                                    std::to_string(flow.port) + " => " +
                                    std::to_string(m_int.maxHops) + "\n";
                }
            }
        }
    }
    for (uint32_t s = 0; s < count; s++)
    {
        m_switches[s].routes = "# The routes of " + m_switches[s].name + " (routing: " + m_routing +
                               ") for " + m_routerProgram + ", made by p4sim-tools\n" + ecn +
                               telemetry[s] + nhops[s] + routes[s];
    }
}

void
P4Scenario::ParseInt(const Json::Value& value)
{
    Fields fields(value, "int", {"collector", "port", "max_hops", "flows"});
    if (m_routing.empty())
    {
        Fail("int",
             "the program of routing adds the telemetry (" + INT_PROGRAM +
                 "): give routing or a topology");
    }
    m_int.on = true;
    auto hostOf = [this](const std::string& where, const std::string& name, const char* runs) {
        int host = FindHost(name);
        if (host < 0)
        {
            Fail(where,
                 FindSwitch(name) >= 0 ? name + " is a switch; " + runs
                                       : "no host named " + Quote(name));
        }
        return uint32_t(host);
    };
    m_int.collector = hostOf(fields.Where("collector"),
                             fields.String("collector"),
                             "the collector runs on a host");
    m_int.port = fields.Uint("port", 65535, 32766);
    if (m_int.port == 0)
    {
        Fail(fields.Where("port"), "must be 1 or more");
    }
    // The program has room for the metadata of 8 switches
    m_int.maxHops = fields.Uint("max_hops", 8, 8);
    if (m_int.maxHops == 0)
    {
        Fail(fields.Where("max_hops"), "must be 1 or more");
    }
    const Json::Value& flows = fields.Get("flows");
    if (!flows.isArray() || flows.empty())
    {
        Fail(fields.Where("flows"),
             flows.isArray() ? "expected a list of one or more flows, got an empty list"
                             : "expected a list of flows, got " + Kind(flows));
    }
    for (Json::ArrayIndex i = 0; i < flows.size(); i++)
    {
        const std::string where = Item(fields.Where("flows"), i);
        Fields entry(flows[i], where, {"from", "to", "port"});
        Int::Flow flow;
        flow.from = hostOf(entry.Where("from"), entry.String("from"), "flows run between hosts");
        flow.to = hostOf(entry.Where("to"), entry.String("to"), "flows run between hosts");
        if (flow.from == flow.to)
        {
            Fail(entry.Where("to"), "the flow goes to its own host");
        }
        flow.port = entry.Uint("port", 65535);
        if (flow.port == 0)
        {
            Fail(entry.Where("port"), "must be 1 or more");
        }
        for (uint32_t j = 0; j < m_int.flows.size(); j++)
        {
            const Int::Flow& other = m_int.flows[j];
            if (other.from == flow.from && other.to == flow.to && other.port == flow.port)
            {
                Fail(where, "watches the same packets as " + Item(fields.Where("flows"), j));
            }
        }
        m_int.flows.push_back(flow);
    }
}

void
P4Scenario::ParseStreams(const Json::Value& list)
{
    if (!list.isArray())
    {
        Fail("streams", "expected a list of streams, got " + Kind(list));
    }
    std::set<std::string> names;
    std::set<std::pair<uint32_t, uint16_t>> discards; // (host, port)
    for (Json::ArrayIndex i = 0; i < list.size(); i++)
    {
        Fields fields(list[i],
                      Item("streams", i),
                      {"name",
                       "from",
                       "to",
                       "headers",
                       "size",
                       "rate",
                       "interval",
                       "pattern",
                       "packets",
                       "start",
                       "stop"});
        Stream stream;
        stream.name = fields.String("name", "stream" + std::to_string(i + 1));
        if (!std::regex_match(stream.name, NAME_RE))
        {
            Fail(fields.Where("name"),
                 "expected a letter, then letters, digits, _, . or -, got " + Quote(stream.name));
        }
        if (!names.insert(stream.name).second)
        {
            Fail(fields.Where("name"), "another stream has the name " + Quote(stream.name));
        }
        stream.from = fields.String("from");
        int from = FindHost(stream.from);
        if (from < 0)
        {
            Fail(fields.Where("from"), "no host named " + Quote(stream.from));
        }
        int to = -1;
        if (fields.Has("to"))
        {
            stream.to = fields.String("to");
            to = FindHost(stream.to);
            if (to < 0)
            {
                Fail(fields.Where("to"), "no host named " + Quote(stream.to));
            }
        }
        const Host& sender = m_hosts[from];
        auto receiver = [&](const std::string& where) -> const Host& {
            if (to < 0)
            {
                Fail(where, "give it, or the host the stream goes to (to)");
            }
            return m_hosts[to];
        };

        // The headers: a name, or a name and its fields
        const Json::Value& headers = fields.Get("headers");
        const std::string at = fields.Where("headers");
        if (!headers.isArray() || headers.empty())
        {
            Fail(at,
                 "expected a list of headers, the outer Ethernet header first, got " +
                     Kind(headers));
        }
        std::vector<Json::Value> settings;
        for (Json::ArrayIndex k = 0; k < headers.size(); k++)
        {
            const Json::Value& item = headers[k];
            std::string name;
            Json::Value given(Json::objectValue);
            if (item.isString())
            {
                name = item.asString();
            }
            else if (item.isObject() && item.size() == 1)
            {
                name = item.getMemberNames()[0];
                given = item[name];
                if (!given.isObject())
                {
                    Fail(Key(Item(at, k), name),
                         "expected a mapping of its fields, got " + Kind(given));
                }
            }
            else
            {
                Fail(Item(at, k),
                     "expected a header, such as ipv4 or {ipv4: {ttl: 8}}, got " + Kind(item));
            }
            if (name != "custom" && HEADERS.count(name) == 0)
            {
                Fail(Item(at, k),
                     "unknown header " + Quote(name) +
                         " (ethernet, vlan, ipv4, udp, vxlan, custom)");
            }
            stream.headers.push_back(name);
            settings.push_back(given);
        }
        if (stream.headers[0] != "ethernet")
        {
            Fail(Item(at, 0),
                 "expected ethernet: the first header is the outer Ethernet header, which the "
                 "device of the host sends");
        }

        // The bytes of the headers after the outer Ethernet header, and their fields
        P4TrafficTemplate& frames = stream.frames;
        frames.stream = i;
        // The destination of the first IPv4 header and the port of the UDP header right
        // after it, if they stay the same: its host gets a sink on the port, so that ns-3
        // does not answer each frame with ICMP "port unreachable"
        int firstIpv4 = -1;
        int64_t ipv4Dst = -1;
        int64_t udpPort = -1;
        for (uint32_t k = 0; k < stream.headers.size(); k++)
        {
            const std::string& name = stream.headers[k];
            const std::string where = Key(Item(at, k), name);
            const std::string next = k + 1 < stream.headers.size() ? stream.headers[k + 1] : "";
            const bool outer = k == 0;
            if (name == "ipv4" && firstIpv4 < 0)
            {
                firstIpv4 = k;
            }

            // The fields of the header, with the values the stream gives
            std::vector<HeaderField> format;
            std::vector<const Json::Value*> values;
            if (name == "custom")
            {
                Fields custom(settings[k], where, {"fields"});
                const Json::Value& customFields = custom.Get("fields");
                if (!customFields.isArray() || customFields.empty())
                {
                    Fail(custom.Where("fields"),
                         "expected a list of fields such as {name: kind, bits: 8, value: 1}, "
                         "got " +
                             Kind(customFields));
                }
                for (Json::ArrayIndex f = 0; f < customFields.size(); f++)
                {
                    Fields field(customFields[f],
                                 Item(custom.Where("fields"), f),
                                 {"name", "bits", "value"});
                    std::string fieldName = field.String("name");
                    if (!std::regex_match(fieldName, NAME_RE))
                    {
                        Fail(field.Where("name"),
                             "expected a letter, then letters, digits, _, . or -, got " +
                                 Quote(fieldName));
                    }
                    uint64_t bits = field.Uint("bits", 64);
                    if (bits == 0)
                    {
                        Fail(field.Where("bits"), "must be 1 to 64");
                    }
                    format.push_back({fieldName, uint32_t(bits), HeaderField::VALUE, 0});
                    values.push_back(field.Has("value") ? &customFields[f]["value"] : nullptr);
                }
            }
            else
            {
                format = HEADERS.at(name);
                std::vector<std::string> keys;
                for (const auto& field : format)
                {
                    keys.push_back(field.name);
                }
                Fields given(settings[k], where, keys);
                for (const auto& field : format)
                {
                    values.push_back(given.Has(field.name) ? &settings[k][field.name] : nullptr);
                }
            }
            uint32_t bits = 0;
            for (const auto& field : format)
            {
                bits += field.bits;
            }
            if (bits % 8 != 0)
            {
                Fail(where,
                     "its fields have " + std::to_string(bits) +
                         " bits, not a whole number of bytes");
            }

            const uint32_t offset = frames.headers.size(); // its first byte
            if (!outer)
            {
                frames.headers.resize(offset + bits / 8, 0);
            }
            P4TrafficTemplate::Ipv4Fill ipv4{offset, true, true};
            bool udpLength = false;
            uint32_t bit = offset * 8;
            for (uint32_t f = 0; f < format.size(); f++)
            {
                const HeaderField& field = format[f];
                const std::string fieldWhere = Key(where, field.name);
                uint64_t value = 0;
                P4TrafficTemplate::Field change;
                bool changes = false;
                if (values[f] != nullptr)
                {
                    if (outer && field.name == "src")
                    {
                        Fail(fieldWhere, "the device of the host sends its own MAC address");
                    }
                    changes = FieldValue(fieldWhere, *values[f], field.bits, &value, &change);
                    if (outer && changes)
                    {
                        Fail(fieldWhere,
                             "the device of the host writes the outer Ethernet header: its "
                             "fields stay the same in all frames");
                    }
                    if (field.from == HeaderField::LENGTH)
                    {
                        ipv4.length = false; // the stream gives it
                    }
                    if (field.from == HeaderField::CHECKSUM)
                    {
                        ipv4.checksum = false;
                    }
                }
                else
                {
                    switch (field.from)
                    {
                    case HeaderField::VALUE:
                        value = field.value;
                        break;
                    case HeaderField::REQUIRED:
                        Fail(where, "missing field " + Quote(field.name));
                    case HeaderField::NEXT_TYPE: {
                        int64_t type = NextEtherType(next);
                        if (type < 0)
                        {
                            Fail(where,
                                 "give type, the EtherType of the next header (" + next + ")");
                        }
                        value = type;
                        break;
                    }
                    case HeaderField::NEXT_PROTOCOL:
                        if (next != "udp" && !next.empty())
                        {
                            Fail(where,
                                 "give protocol, the IP protocol of the next header (" + next +
                                     ")");
                        }
                        value = next == "udp" ? IP_UDP : 253; // 253: for experiments (RFC 3692)
                        break;
                    case HeaderField::UDP_PORT:
                        if (next != "vxlan")
                        {
                            Fail(where, "missing field \"dst_port\"");
                        }
                        value = 4789;
                        break;
                    case HeaderField::LENGTH:
                        udpLength = name == "udp";
                        break;
                    case HeaderField::CHECKSUM:
                        break;
                    case HeaderField::SEQUENCE:
                        changes = true;
                        change.kind = P4TrafficTemplate::Field::INCREMENT;
                        change.first = 0;
                        change.last = 0xffff;
                        break;
                    case HeaderField::SRC_MAC:
                        value = MacNumber(sender.mac);
                        break;
                    case HeaderField::DST_MAC: {
                        const Host& host = receiver(fieldWhere);
                        uint32_t mask = PrefixMask(sender.prefix);
                        bool local =
                            (ParseIpv4("", sender.ip) & mask) == (ParseIpv4("", host.ip) & mask);
                        // The outer header goes to the gateway unless the receiver is in the
                        // network
                        value = MacNumber(outer && !local && !sender.gatewayMac.empty()
                                              ? sender.gatewayMac
                                              : host.mac);
                        break;
                    }
                    case HeaderField::SRC_IP:
                        value = ParseIpv4("", sender.ip);
                        break;
                    case HeaderField::DST_IP:
                        value = ParseIpv4("", receiver(fieldWhere).ip);
                        break;
                    }
                }

                if (outer)
                {
                    if (field.name == "dst")
                    {
                        frames.destination = MacOf(value);
                    }
                    else if (field.name == "type")
                    {
                        frames.etherType = uint16_t(value);
                    }
                }
                else if (changes)
                {
                    change.offset = bit;
                    change.bits = field.bits;
                    frames.fields.push_back(change);
                }
                else
                {
                    P4TrafficTemplate::WriteBits(frames.headers, bit, field.bits, value);
                }
                if (name == "ipv4" && field.name == "dst" && int(k) == firstIpv4)
                {
                    ipv4Dst = changes ? -1 : int64_t(value);
                }
                if (name == "udp" && field.name == "dst_port" && int(k) == firstIpv4 + 1)
                {
                    udpPort = changes ? -1 : int64_t(value);
                }
                bit += outer ? 0 : field.bits;
            }
            if (name == "ipv4" && (ipv4.length || ipv4.checksum))
            {
                frames.ipv4.push_back(ipv4);
            }
            if (name == "udp" && udpLength)
            {
                frames.udp.push_back({offset});
            }
        }
        for (uint32_t h = 0; h < m_hosts.size() && ipv4Dst >= 0 && udpPort >= 0; h++)
        {
            if (ParseIpv4("", m_hosts[h].ip) != uint64_t(ipv4Dst))
            {
                continue;
            }
            bool listens = false; // an application of the scenario takes the frames
            for (const auto& app : m_apps)
            {
                listens |= app.host == m_hosts[h].name && app.port == udpPort &&
                           (app.type == "udp-echo-server" || app.type == "udp-server" ||
                            (app.type == "packet-sink" && app.protocol == "udp"));
            }
            if (!listens)
            {
                discards.insert({h, uint16_t(udpPort)});
            }
        }

        // The size of the frames and the time between them
        const uint32_t smallest = P4TrafficTemplate::ETHERNET_SIZE + frames.headers.size() +
                                  P4TrafficTemplate::TRAILER_SIZE;
        const uint32_t largest = 1514; // the MTU of the hosts and the Ethernet header
        frames.frameSize = fields.Has("size") ? fields.Uint("size", largest) : smallest;
        if (frames.frameSize < smallest)
        {
            Fail(fields.Has("size") ? fields.Where("size") : at,
                 "must be " + std::to_string(smallest) +
                     " or more: the headers and the trailer of " +
                     std::to_string(P4TrafficTemplate::TRAILER_SIZE) + " bytes");
        }
        if (frames.frameSize > largest)
        {
            Fail(at,
                 "the headers and the trailer have " + std::to_string(smallest) +
                     " bytes; a frame has at most " + std::to_string(largest));
        }
        if (fields.Has("rate") == fields.Has("interval"))
        {
            Fail(fields.Where(), "give rate or interval, one of them");
        }
        if (fields.Has("rate"))
        {
            const Json::Value& rate = fields.Get("rate");
            if (!rate.isString() || !std::regex_match(rate.asString(), RATE_RE) ||
                DataRate(rate.asString()).GetBitRate() == 0)
            {
                Fail(fields.Where("rate"),
                     "expected a rate above 0, such as \"10Mbps\", got " + Kind(rate));
            }
            stream.interval = DataRate(rate.asString()).CalculateBytesTxTime(frames.frameSize);
            if (!stream.interval.IsStrictlyPositive())
            {
                Fail(fields.Where("rate"), "less than 1 ns between two frames");
            }
        }
        else
        {
            stream.interval = fields.Duration("interval");
            if (!stream.interval.IsStrictlyPositive())
            {
                Fail(fields.Where("interval"), "must be above 0");
            }
        }
        std::string pattern = fields.String("pattern", "constant");
        if (pattern != "constant" && pattern != "poisson")
        {
            Fail(fields.Where("pattern"), "expected constant or poisson, got " + Quote(pattern));
        }
        stream.poisson = pattern == "poisson";
        if (fields.Has("packets"))
        {
            stream.packets = fields.Uint("packets", UINT64_MAX);
            if (stream.packets == 0)
            {
                Fail(fields.Where("packets"), "must be 1 or more");
            }
        }
        stream.start = fields.Has("start") ? fields.Duration("start") : Time(0);
        stream.stop = fields.Has("stop") ? fields.Duration("stop") : m_stop;
        if (stream.start >= m_stop)
        {
            Fail(fields.Where("start"),
                 "the simulation stops before, at " + Seconds17(m_stop) + "s");
        }
        if (stream.stop <= stream.start)
        {
            Fail(fields.Where("stop"), "the stream stops before it starts");
        }
        m_streams.push_back(stream);
    }
    m_discards.assign(discards.begin(), discards.end());
}

void
P4Scenario::ParseTcp(const Json::Value& tcp)
{
    Fields fields(tcp, "tcp", {"congestion", "segment_size", "min_rto", "ecn", "delayed_ack"});
    if (fields.Has("congestion"))
    {
        std::string name = fields.String("congestion");
        std::vector<std::string> names;
        for (const auto& [known, type] : CONGESTION_CONTROLS)
        {
            names.push_back(known);
            if (known == name)
            {
                m_tcpCongestion = type;
            }
        }
        if (m_tcpCongestion.empty())
        {
            std::string last = names.back();
            names.pop_back();
            Fail(fields.Where("congestion"),
                 "expected " + Join(names) + " or " + last + ", got " + Quote(name));
        }
    }
    if (fields.Has("segment_size"))
    {
        // 32 bytes of TCP with its timestamps and 20 of IPv4 fill the MTU of the hosts
        m_tcpSegmentSize = fields.Uint("segment_size", 1448);
        if (m_tcpSegmentSize == 0)
        {
            Fail(fields.Where("segment_size"), "must be 1 or more");
        }
    }
    if (fields.Has("min_rto"))
    {
        m_tcpMinRto = fields.Duration("min_rto");
        if (!m_tcpMinRto.IsStrictlyPositive())
        {
            Fail(fields.Where("min_rto"), "must be above 0");
        }
    }
    if (fields.Has("ecn"))
    {
        m_tcpEcn = fields.Bool("ecn", false) ? "On" : "Off";
    }
    if (fields.Has("delayed_ack"))
    {
        const Json::Value& value = fields.Get("delayed_ack");
        if (value.isBool())
        {
            if (value.asBool())
            {
                Fail(fields.Where("delayed_ack"), "expected false or a time such as 1ms, got true");
            }
            m_tcpAckEach = true;
        }
        else
        {
            m_tcpDelayedAck = fields.Duration("delayed_ack");
            if (!m_tcpDelayedAck.IsStrictlyPositive())
            {
                Fail(fields.Where("delayed_ack"), "must be above 0");
            }
        }
    }
    // A receiver of ns-3 holds the ACK of a lone segment until the delayed ACK
    // times out. A sender with a window of one segment then retransmits it at
    // each timeout, if that comes first, and stays at one segment. A key left
    // out keeps the default of ns-3 as it is now.
    Time minRto =
        m_tcpMinRto.IsStrictlyPositive()
            ? m_tcpMinRto
            : DynamicCast<const TimeValue>(CurrentDefault(TcpSocketBase::GetTypeId(), "MinRto"))
                  ->Get();
    Time delayedAck =
        m_tcpDelayedAck.IsStrictlyPositive()
            ? m_tcpDelayedAck
            : DynamicCast<const TimeValue>(CurrentDefault(TcpSocket::GetTypeId(), "DelAckTimeout"))
                  ->Get();
    bool ackEach =
        m_tcpAckEach ||
        (!fields.Has("delayed_ack") &&
         DynamicCast<const UintegerValue>(CurrentDefault(TcpSocket::GetTypeId(), "DelAckCount"))
                 ->Get() <= 1);
    if (!ackEach && minRto <= delayedAck)
    {
        Fail(fields.Where(fields.Has("min_rto") ? "min_rto" : "delayed_ack"),
             "the shortest retransmission timeout (" + ShortTime(minRto) +
                 ") must be longer than the delay of an ACK (" + ShortTime(delayedAck) +
                 "), or a window of one segment waits for a timeout each time: give "
                 "delayed_ack a shorter time, or false");
    }
}

void
P4Scenario::ParseWorkloads(const Json::Value& list)
{
    if (!list.isArray())
    {
        Fail("workloads", "expected a list of workloads, got " + Kind(list));
    }
    for (Json::ArrayIndex i = 0; i < list.size(); i++)
    {
        Fields fields(list[i],
                      Item("workloads", i),
                      {"name",
                       "hosts",
                       "cdf",
                       "size",
                       "load",
                       "pattern",
                       "to",
                       "port",
                       "flows",
                       "start",
                       "stop"});
        Workload workload;
        workload.name = fields.String("name", "workload" + std::to_string(i + 1));
        if (!std::regex_match(workload.name, NAME_RE))
        {
            Fail(fields.Where("name"),
                 "expected a letter, then letters, digits, _, . or -, got " + Quote(workload.name));
        }
        for (const auto& other : m_workloads)
        {
            if (other.name == workload.name)
            {
                Fail(fields.Where("name"), "another workload has the name " + Quote(workload.name));
            }
        }

        // The hosts: all, or those it names
        if (fields.Has("hosts"))
        {
            const Json::Value& hosts = fields.Get("hosts");
            if (!hosts.isArray())
            {
                Fail(fields.Where("hosts"), "expected a list of hosts, got " + Kind(hosts));
            }
            for (Json::ArrayIndex k = 0; k < hosts.size(); k++)
            {
                std::string where = Item(fields.Where("hosts"), k);
                if (!hosts[k].isString())
                {
                    Fail(where, "expected the name of a host, got " + Kind(hosts[k]));
                }
                std::string name = hosts[k].asString();
                int host = FindHost(name);
                if (host < 0)
                {
                    Fail(where,
                         FindSwitch(name) >= 0 ? name + " is a switch; flows run between hosts"
                                               : "no host named " + Quote(name));
                }
                if (std::find(workload.hosts.begin(), workload.hosts.end(), host) !=
                    workload.hosts.end())
                {
                    Fail(where, name + " is in the list already");
                }
                workload.hosts.push_back(host);
            }
        }
        else
        {
            for (uint32_t h = 0; h < m_hosts.size(); h++)
            {
                workload.hosts.push_back(h);
            }
        }
        if (workload.hosts.size() < 2)
        {
            Fail(fields.Has("hosts") ? fields.Where("hosts") : fields.Where(),
                 "a workload needs two hosts or more");
        }

        // The sizes of the flows: a CDF, or one size
        if (fields.Has("cdf") == fields.Has("size"))
        {
            Fail(fields.Where(), "give cdf or size, one of them");
        }
        if (fields.Has("size"))
        {
            uint64_t size = fields.Uint("size", UINT64_MAX);
            if (size < P4FlowSender::HEADER_SIZE)
            {
                Fail(fields.Where("size"),
                     "must be " + std::to_string(P4FlowSender::HEADER_SIZE) +
                         " or more: each flow starts with a header of that many bytes");
            }
            workload.sizes = P4FlowSizeCdf::Fixed(size);
        }
        else
        {
            // A name is one of the files in cdf/ of p4sim-tools; else a path
            std::string cdf = fields.String("cdf");
            std::string path;
            if (std::regex_match(cdf, NAME_RE) && cdf.find('.') == std::string::npos)
            {
                namespace fs = std::filesystem;
                std::vector<std::string> names;
                std::error_code error;
                fs::path folder = fs::path(GetToolsDir()) / "cdf";
                for (const auto& entry : fs::directory_iterator(folder, error))
                {
                    if (entry.path().extension() == ".txt")
                    {
                        names.push_back(entry.path().stem().string());
                    }
                }
                std::sort(names.begin(), names.end());
                if (std::find(names.begin(), names.end(), cdf) == names.end())
                {
                    Fail(fields.Where("cdf"),
                         "no distribution named " + Quote(cdf) + " (" +
                             (names.empty() ? std::string("none in ") + folder.string()
                                            : Join(names)) +
                             "); a file has a path, such as ./" + cdf + ".txt");
                }
                path = (folder / (cdf + ".txt")).string();
            }
            else
            {
                path = ResolvePath(fields.Where("cdf"), cdf);
            }
            std::ifstream in(path);
            std::ostringstream text;
            text << in.rdbuf();
            try
            {
                workload.sizes = P4FlowSizeCdf::Parse(text.str());
            }
            catch (const std::invalid_argument& error)
            {
                Fail(fields.Where("cdf"), path + ", " + error.what());
            }
        }

        const Json::Value& load = fields.Get("load");
        if (!load.isNumeric() || load.asDouble() <= 0 || load.asDouble() > 1)
        {
            Fail(fields.Where("load"),
                 "expected a number above 0 and at most 1, the share of the links of the hosts, "
                 "got " +
                     (load.isNumeric() ? NumberText(load.asDouble()) : Kind(load)));
        }
        workload.load = load.asDouble();

        workload.pattern = fields.String("pattern", "random");
        if (workload.pattern != "random" && workload.pattern != "permutation" &&
            workload.pattern != "incast")
        {
            Fail(fields.Where("pattern"),
                 "expected random, permutation or incast, got " + Quote(workload.pattern));
        }
        if (workload.pattern == "incast")
        {
            std::string to = fields.String("to");
            workload.to = FindHost(to);
            if (std::find(workload.hosts.begin(), workload.hosts.end(), workload.to) ==
                workload.hosts.end())
            {
                Fail(fields.Where("to"),
                     workload.to < 0 ? "no host named " + Quote(to)
                                     : to + " is not one of the hosts of the workload");
            }
        }
        else if (fields.Has("to"))
        {
            Fail(fields.Where("to"), "only incast sends all flows to one host");
        }

        workload.port = fields.Uint("port", 65535, WORKLOAD_PORT + i);
        if (workload.port == 0)
        {
            Fail(fields.Where("port"), "must be 1 to 65535");
        }
        for (uint32_t w = 0; w < m_workloads.size(); w++)
        {
            if (m_workloads[w].port == workload.port)
            {
                Fail(fields.Has("port") ? fields.Where("port") : fields.Where(),
                     Item("workloads", w) + " has TCP port " + std::to_string(workload.port) +
                         "; give each workload a port of its own");
            }
        }
        for (uint32_t a = 0; a < m_apps.size(); a++)
        {
            const Application& app = m_apps[a];
            if (app.protocol == "tcp" && app.to.empty() && app.port == workload.port &&
                std::find(workload.hosts.begin(), workload.hosts.end(), FindHost(app.host)) !=
                    workload.hosts.end())
            {
                Fail(fields.Has("port") ? fields.Where("port") : fields.Where(),
                     Item("applications", a) + " listens on TCP port " +
                         std::to_string(workload.port) + " of " + app.host +
                         "; give the workload another port");
            }
        }

        if (fields.Has("flows"))
        {
            workload.flows = fields.Uint("flows", UINT64_MAX);
            if (workload.flows == 0)
            {
                Fail(fields.Where("flows"), "must be 1 or more");
            }
        }
        workload.start = fields.Has("start") ? fields.Duration("start") : Time(0);
        workload.stop = fields.Has("stop") ? fields.Duration("stop") : m_stop;
        if (workload.start >= m_stop)
        {
            Fail(fields.Where("start"),
                 "the simulation stops before, at " + Seconds17(m_stop) + "s");
        }
        if (workload.stop <= workload.start)
        {
            Fail(fields.Where("stop"), "the workload stops before it starts");
        }
        if (workload.stop > m_stop)
        {
            Fail(fields.Where("stop"),
                 "the simulation stops before, at " + Seconds17(m_stop) + "s");
        }
        m_workloads.push_back(workload);
    }
}

std::string
P4Scenario::ResolvePath(const std::string& where, const std::string& path) const
{
    namespace fs = std::filesystem;
    const std::string prefix = "p4sim:";
    const std::string toolsPrefix = "tools:";
    fs::path resolved;
    if (path.rfind(prefix, 0) == 0)
    {
        resolved = fs::path(GetP4SimDir()) / path.substr(prefix.size());
    }
    else if (path.rfind(toolsPrefix, 0) == 0)
    {
        resolved = fs::path(GetToolsDir()) / path.substr(toolsPrefix.size());
    }
    else if (fs::path(path).is_absolute())
    {
        resolved = path;
    }
    else
    {
        resolved = fs::path(m_baseDir) / path;
    }
    resolved = resolved.lexically_normal();
    std::error_code error;
    if (path.empty() || !fs::is_regular_file(resolved, error))
    {
        Fail(where,
             "no file " + resolved.string() +
                 (path != resolved.string() ? " (" + Quote(path) + ")" : ""));
    }
    return resolved.string();
}

int
P4Scenario::FindSwitch(const std::string& name) const
{
    auto it = m_switchByName.find(name);
    return it == m_switchByName.end() ? -1 : int(it->second);
}

int
P4Scenario::FindHost(const std::string& name) const
{
    auto it = m_hostByName.find(name);
    return it == m_hostByName.end() ? -1 : int(it->second);
}

void
P4Scenario::SetOutputDir(const std::string& dir)
{
    if (dir.empty())
    {
        Fail("", "SetOutputDir(): expected a folder");
    }
    m_outputDir = dir;
    m_outputDirSet = true;
}

void
P4Scenario::Build()
{
    if (!m_loaded)
    {
        Fail("", "Build() needs a scenario: call Load() first");
    }
    if (m_built)
    {
        Fail("", "Build() runs once");
    }
    m_built = true;
    RngSeedManager::SetSeed(m_seed);
    RngSeedManager::SetRun(m_run);
#ifdef P4SIM_TOOLS_MTP
    if (m_threads > 0)
    {
        P4MtpHelper::Enable(m_threads);
    }
#endif
    BuildOutputDir();
    BuildNodes();
    BuildLinks();
    BuildAddresses();
    BuildTcp();
    BuildApplications();
    BuildStreams();
    BuildWorkloads();
    BuildInt();
    BuildOutputs();
}

void
P4Scenario::BuildInt()
{
    if (!m_int.on)
    {
        return;
    }
    for (uint32_t h = 0; h < m_hosts.size(); h++)
    {
        m_hostByAddress[Ipv4Address(m_hosts[h].ip.c_str()).Get()] = h;
    }
    m_intCollector = CreateObject<P4IntCollector>();
    m_intCollector->SetAttribute("Port", UintegerValue(m_int.port));
    m_hosts[m_int.collector].node->AddApplication(m_intCollector);
    m_intCollector->SetStartTime(Seconds(0));
    m_intCollector->TraceConnectWithoutContext("Report",
                                               MakeCallback(&P4Scenario::IntReport, this));
}

void
P4Scenario::IntReport(const P4IntCollector::Report& report)
{
    // In the context of the collector: with Unison, only its thread writes the rows
    const int64_t now = Simulator::Now().GetNanoSeconds();
    const uint64_t number = m_intReports++;
    auto hostOf = [this](Ipv4Address address) {
        auto host = m_hostByAddress.find(address.Get());
        if (host != m_hostByAddress.end())
        {
            return m_hosts[host->second].name;
        }
        std::ostringstream text;
        text << address;
        return text.str();
    };
    std::string flow;
    for (uint32_t f = 0; f < m_int.flows.size() && flow.empty(); f++)
    {
        const Int::Flow& watched = m_int.flows[f];
        if (Ipv4Address(m_hosts[watched.from].ip.c_str()) == report.source &&
            Ipv4Address(m_hosts[watched.to].ip.c_str()) == report.destination &&
            watched.port == report.destinationPort)
        {
            flow = std::to_string(f);
        }
    }
    const std::string head = std::to_string(now) + "," + std::to_string(number) + "," + flow + "," +
                             hostOf(report.source) + "," + hostOf(report.destination) + ",";
    for (uint32_t h = 0; h < report.hops.size(); h++)
    {
        const P4IntCollector::Hop& hop = report.hops[h];
        const std::string name = hop.switchId >= 1 && hop.switchId <= m_switches.size()
                                     ? m_switches[hop.switchId - 1].name
                                     : std::to_string(hop.switchId);
        std::string row = head + std::to_string(h) + "," + name + "," +
                          std::to_string(hop.ingressPort) + "," + std::to_string(hop.egressPort) +
                          ",";
        // The sink's latency and queue would be those of the port to the collector
        if (!report.exceeded && h + 1 == report.hops.size())
        {
            row += ",,";
        }
        else
        {
            row += std::to_string(hop.hopLatency) + "," + std::to_string(hop.queueId) + "," +
                   std::to_string(hop.queueOccupancy);
        }
        m_intRows.push_back(row);
    }
}

void
P4Scenario::BuildOutputDir()
{
    namespace fs = std::filesystem;
    std::error_code error;
    fs::path tables = fs::path(m_outputDir) / "tables";
    fs::create_directories(m_routing.empty() ? fs::path(m_outputDir) : tables, error);
    if (error || !fs::is_directory(m_outputDir))
    {
        Fail("output.dir", "cannot create the folder " + m_outputDir + ": " + error.message());
    }
    if (!m_network.empty())
    {
        WriteFile("network.json", m_network);
    }
    if (!m_routing.empty())
    {
        // The switches load the tables that routing made from these files
        for (auto& sw : m_switches)
        {
            WriteFile("tables/" + sw.name + ".txt", sw.routes, false);
            sw.flowTable = (tables / (sw.name + ".txt")).string();
        }
        m_outputFiles.push_back("tables/");
    }
}

void
P4Scenario::BuildNodes()
{
    for (auto& sw : m_switches)
    {
        sw.node = CreateObject<Node>();
        P4Helper p4;
        p4.SetDeviceAttribute("JsonPath", StringValue(sw.program));
        p4.SetDeviceAttribute("FlowTablePath", StringValue(sw.flowTable));
        p4.SetDeviceAttribute("P4SwitchArch", UintegerValue(sw.arch));
        for (const auto& [name, value] : sw.attributes)
        {
            p4.SetDeviceAttribute(name, StringValue(value));
        }
        sw.device = DynamicCast<P4SwitchNetDevice>(p4.Install(sw.node).Get(0));
    }
    for (auto& host : m_hosts)
    {
        host.node = CreateObject<Node>();
    }
}

void
P4Scenario::BuildLinks()
{
    ObjectFactory channelFactory("ns3::SwitchedEthernetChannel");
    std::vector<Ptr<SwitchedEthernetChannel>> channels;
    for (const auto& link : m_links)
    {
        channelFactory.Set("DataRate", StringValue(link.rate));
        channelFactory.Set("Delay", StringValue(link.delay));
        channelFactory.Set("Framing", StringValue(link.framing));
        channels.push_back(channelFactory.Create<SwitchedEthernetChannel>());
    }

    // Attach() numbers the ports of a switch in the order of the calls
    for (uint32_t s = 0; s < m_switches.size(); s++)
    {
        std::vector<Ptr<SwitchedEthernetChannel>> byPort(m_switches[s].ports);
        for (uint32_t i = 0; i < m_links.size(); i++)
        {
            if (FindSwitch(m_links[i].from) == int(s))
            {
                byPort[m_links[i].fromPort] = channels[i];
            }
            if (FindSwitch(m_links[i].to) == int(s))
            {
                byPort[m_links[i].toPort] = channels[i];
            }
        }
        for (const auto& channel : byPort)
        {
            m_switches[s].device->Attach(channel);
        }
    }

    // The hosts, as SwitchedEthernetHelper connects them
    ObjectFactory queueFactory("ns3::DropTailQueue<Packet>");
    for (auto& host : m_hosts)
    {
        Ptr<SwitchedEthernetHostDevice> device = CreateObject<SwitchedEthernetHostDevice>();
        device->SetAddress(Mac48Address(host.mac.c_str()));
        Ptr<Queue<Packet>> queue = queueFactory.Create<Queue<Packet>>();
        device->SetQueue(queue);
        host.node->AddDevice(device);
        device->Attach(channels[host.link]);
        // The device stops the traffic control layer while its queue is full
        Ptr<NetDeviceQueueInterface> queueInterface = CreateObject<NetDeviceQueueInterface>();
        queueInterface->GetTxQueue(0)->ConnectQueueTraces(queue);
        device->AggregateObject(queueInterface);
        host.device = device;
    }
}

void
P4Scenario::BuildAddresses()
{
    NodeContainer hostNodes;
    for (const auto& host : m_hosts)
    {
        hostNodes.Add(host.node);
    }
    InternetStackHelper internet;
    internet.Install(hostNodes);

    Ipv4StaticRoutingHelper routing;
    std::vector<uint32_t> interfaces;
    for (const auto& host : m_hosts)
    {
        Ptr<Ipv4> ipv4 = host.node->GetObject<Ipv4>();
        int32_t interface = ipv4->AddInterface(host.device);
        std::string mask = "/" + std::to_string(host.prefix);
        ipv4->AddAddress(
            interface,
            Ipv4InterfaceAddress(Ipv4Address(host.ip.c_str()), Ipv4Mask(mask.c_str())));
        ipv4->SetMetric(interface, 1);
        ipv4->SetUp(interface);
        // The queue disc that Ipv4AddressHelper gives a device: packets wait in it
        // while the queue of the device is full, instead of being dropped there
        TrafficControlHelper::Default(1).Install(host.device);
        if (!host.gateway.empty())
        {
            routing.GetStaticRouting(ipv4)->SetDefaultRoute(Ipv4Address(host.gateway.c_str()),
                                                            interface);
        }
        interfaces.push_back(interface);
    }
    if (!m_staticArp)
    {
        return;
    }

    // Static ARP: each host knows the MAC addresses of the hosts in its network
    // and of its gateway, as in the p4lang tutorials
    for (uint32_t i = 0; i < m_hosts.size(); i++)
    {
        const Host& host = m_hosts[i];
        Ptr<ArpCache> arp =
            host.node->GetObject<Ipv4L3Protocol>()->GetInterface(interfaces[i])->GetArpCache();
        auto add = [&arp](const std::string& ip, const std::string& mac) {
            Ipv4Address address(ip.c_str());
            ArpCache::Entry* entry = arp->Lookup(address);
            if (!entry)
            {
                entry = arp->Add(address);
            }
            entry->SetMacAddress(Mac48Address(mac.c_str()));
            entry->MarkPermanent();
        };
        Ipv4Mask mask(("/" + std::to_string(host.prefix)).c_str());
        for (const auto& other : m_hosts)
        {
            if (&other != &host &&
                mask.IsMatch(Ipv4Address(host.ip.c_str()), Ipv4Address(other.ip.c_str())))
            {
                add(other.ip, other.mac);
            }
        }
        if (!host.gateway.empty())
        {
            add(host.gateway, host.gatewayMac);
        }
    }
}

void
P4Scenario::BuildApplications()
{
    m_results.assign(m_apps.size(), AppResult());
    for (uint32_t i = 0; i < m_apps.size(); i++)
    {
        const Application& app = m_apps[i];
        Ptr<Node> node = m_hosts[FindHost(app.host)].node;
        Ipv4Address to = app.to.empty() ? Ipv4Address::GetAny()
                                        : Ipv4Address(m_hosts[FindHost(app.to)].ip.c_str());
        std::string socket =
            app.protocol == "tcp" ? "ns3::TcpSocketFactory" : "ns3::UdpSocketFactory";
        auto install = [&app, &node](auto& helper) {
            for (const auto& [name, value] : app.attributes)
            {
                helper.SetAttribute(name, StringValue(value));
            }
            return helper.Install(node);
        };
        ApplicationContainer apps;
        AppResult& result = m_results[i];
        if (app.type == "udp-echo-server")
        {
            UdpEchoServerHelper helper(app.port);
            apps = install(helper);
            result.rxPackets = result.rxBytes = 0;
            ConnectRx(apps.Get(0), &result, false);
        }
        else if (app.type == "udp-echo-client")
        {
            UdpEchoClientHelper helper(to, app.port);
            apps = install(helper);
            result.txPackets = result.txBytes = result.rxPackets = result.rxBytes = 0;
            ConnectTrace(apps.Get(0), "Tx", MakeBoundCallback(&CountTx, &result));
            ConnectTrace(apps.Get(0), "Rx", MakeBoundCallback(&CountRx, &result));
        }
        else if (app.type == "udp-server")
        {
            UdpServerHelper helper(app.port);
            apps = install(helper);
            result.rxPackets = result.rxBytes = result.lost = 0;
            ConnectRx(apps.Get(0), &result, false);
        }
        else if (app.type == "udp-client")
        {
            UdpClientHelper helper(to, app.port);
            apps = install(helper);
            result.txPackets = result.txBytes = 0;
            ConnectTrace(apps.Get(0), "Tx", MakeBoundCallback(&CountTx, &result));
        }
        else if (app.type == "packet-sink")
        {
            PacketSinkHelper helper(socket, InetSocketAddress(Ipv4Address::GetAny(), app.port));
            apps = install(helper);
            result.rxPackets = result.rxBytes = 0;
            ConnectRx(apps.Get(0), &result, true);
        }
        else if (app.type == "onoff")
        {
            OnOffHelper helper(socket, InetSocketAddress(to, app.port));
            apps = install(helper);
            result.txPackets = result.txBytes = 0;
            ConnectTrace(apps.Get(0), "Tx", MakeBoundCallback(&CountTx, &result));
        }
        else
        {
            BulkSendHelper helper(socket, InetSocketAddress(to, app.port));
            apps = install(helper);
            result.txPackets = result.txBytes = 0;
            ConnectTrace(apps.Get(0), "Tx", MakeBoundCallback(&CountTx, &result));
        }
        apps.Start(app.start);
        apps.Stop(app.stop);
        m_appObjects.push_back(apps.Get(0));
    }
}

void
P4Scenario::BuildStreams()
{
    if (m_streams.empty())
    {
        return;
    }
    // Each host counts the frames of the streams that reach it. The applications
    // open packet sockets, whose factory each host gets here, before the run
    PacketSocketHelper packetSockets;
    for (const auto& host : m_hosts)
    {
        if (!host.node->GetObject<PacketSocketFactory>())
        {
            packetSockets.Install(host.node);
        }
        Ptr<P4TrafficReceiver> receiver = CreateObject<P4TrafficReceiver>();
        receiver->SetDevice(host.device);
        host.node->AddApplication(receiver);
        receiver->SetStartTime(Time(0));
        receiver->SetStopTime(m_stop);
        m_receivers.push_back(receiver);
    }
    // A sink takes the outer UDP of the frames where no application does: else
    // the IPv4 of the host would answer each frame with ICMP "port unreachable"
    for (const auto& [host, port] : m_discards)
    {
        PacketSinkHelper sink("ns3::UdpSocketFactory",
                              InetSocketAddress(Ipv4Address::GetAny(), port));
        ApplicationContainer apps = sink.Install(m_hosts[host].node);
        apps.Start(Time(0));
        apps.Stop(m_stop);
    }
    for (uint32_t s = 0; s < m_streams.size(); s++)
    {
        const Stream& stream = m_streams[s];
        const Host& host = m_hosts[FindHost(stream.from)];
        Ptr<P4TrafficSender> sender = CreateObject<P4TrafficSender>();
        sender->SetTemplate(stream.frames);
        sender->SetDevice(host.device);
        sender->SetAttribute("Interval", TimeValue(stream.interval));
        sender->SetAttribute("Poisson", BooleanValue(stream.poisson));
        sender->SetAttribute("MaxPackets", UintegerValue(stream.packets));
        // Its random values depend only on seed, run and its place in the list
        sender->AssignStreams(2 * s);
        host.node->AddApplication(sender);
        sender->SetStartTime(stream.start);
        sender->SetStopTime(stream.stop);
        m_senders.push_back(sender);
    }
}

void
P4Scenario::BuildTcp()
{
    // Key tcp sets defaults of ns-3's TCP for this run; Run() and the
    // destructor put back what they were, so that the next scenario in the same
    // program, or the rest of it, starts from them again
    auto set = [this](TypeId tid, const std::string& name, const AttributeValue& value) {
        const std::string path = tid.GetName() + "::" + name;
        m_savedDefaults.emplace_back(path, CurrentDefault(tid, name)->Copy());
        Config::SetDefault(path, value);
    };
    if (m_tcpSegmentSize > 0)
    {
        set(TcpSocket::GetTypeId(), "SegmentSize", UintegerValue(m_tcpSegmentSize));
    }
    if (m_tcpMinRto.IsStrictlyPositive())
    {
        set(TcpSocketBase::GetTypeId(), "MinRto", TimeValue(m_tcpMinRto));
    }
    if (!m_tcpEcn.empty())
    {
        set(TcpSocketBase::GetTypeId(), "UseEcn", StringValue(m_tcpEcn));
    }
    if (m_tcpDelayedAck.IsStrictlyPositive())
    {
        set(TcpSocket::GetTypeId(), "DelAckTimeout", TimeValue(m_tcpDelayedAck));
    }
    if (m_tcpAckEach)
    {
        set(TcpSocket::GetTypeId(), "DelAckCount", UintegerValue(1));
    }
    if (!m_tcpCongestion.empty())
    {
        for (const auto& host : m_hosts)
        {
            host.node->GetObject<TcpL4Protocol>()->SetAttribute(
                "SocketType",
                TypeIdValue(TypeId::LookupByName(m_tcpCongestion)));
        }
    }
}

P4Scenario::Path
P4Scenario::HostPath(uint32_t from, uint32_t to) const
{
    // The switches are nodes 0 to S-1, the hosts S to S+H-1. Dijkstra by the
    // number of links, then by the delay
    const uint32_t switches = m_switches.size();
    const uint32_t nodes = switches + m_hosts.size();
    auto node = [this, switches](const std::string& name) {
        int sw = FindSwitch(name);
        return sw >= 0 ? uint32_t(sw) : switches + FindHost(name);
    };
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> next(nodes); // (node, link)
    for (uint32_t l = 0; l < m_links.size(); l++)
    {
        uint32_t a = node(m_links[l].from);
        uint32_t b = node(m_links[l].to);
        next[a].emplace_back(b, l);
        next[b].emplace_back(a, l);
    }
    using Cost = std::pair<uint64_t, int64_t>; // links, delay in ns
    std::vector<Cost> cost(nodes, {UINT64_MAX, 0});
    std::vector<int64_t> via(nodes, -1); // the link that reaches a node
    std::set<std::pair<Cost, uint32_t>> open;
    cost[switches + from] = {0, 0};
    open.insert({cost[switches + from], switches + from});
    while (!open.empty())
    {
        auto [c, n] = *open.begin();
        open.erase(open.begin());
        // A host forwards nothing: only the sender starts a path
        if (n >= switches && n != switches + from)
        {
            continue;
        }
        for (const auto& [m, l] : next[n])
        {
            Cost reach{c.first + 1, c.second + Time(m_links[l].delay).GetNanoSeconds()};
            if (reach < cost[m])
            {
                open.erase({cost[m], m});
                cost[m] = reach;
                via[m] = l;
                open.insert({reach, m});
            }
        }
    }
    Path path;
    for (uint32_t n = switches + to; n != switches + from;)
    {
        if (via[n] < 0)
        {
            Fail("workloads", "no path from " + m_hosts[from].name + " to " + m_hosts[to].name);
        }
        const Link& link = m_links[via[n]];
        path.links.insert(path.links.begin(), via[n]);
        n = node(link.from) == n ? node(link.to) : node(link.from);
        if (n < switches)
        {
            path.switches.insert(path.switches.begin(), n);
        }
    }
    return path;
}

int64_t
P4Scenario::IdealFlowTime(const Path& path, uint64_t bytes) const
{
    // The segments of TCP and the bytes around them: TCP (with its timestamps),
    // IPv4 and Ethernet; on a link with Ethernet framing also the preamble, the
    // FCS, the padding to 64 bytes and the gap after the frame
    const uint32_t mss =
        DynamicCast<const UintegerValue>(CurrentDefault(TcpSocket::GetTypeId(), "SegmentSize"))
            ->Get();
    const bool timestamps =
        DynamicCast<const BooleanValue>(CurrentDefault(TcpSocketBase::GetTypeId(), "Timestamp"))
            ->Get();
    const uint32_t headers = (timestamps ? 32 : 20) + 20 + 14;
    auto wire = [this, headers](uint32_t link, uint64_t payload) {
        uint64_t frame = payload + headers;
        return m_links[link].framing == "Ethernet" ? std::max<uint64_t>(frame, 60) + 24 : frame;
    };
    auto seconds = [this](uint32_t link, uint64_t wireBytes) {
        return wireBytes * 8.0 / DataRate(m_links[link].rate).GetBitRate() * 1e9;
    };

    // The delays of the links and the pipelines of the switches, one way
    double oneWay = 0;
    for (uint32_t link : path.links)
    {
        oneWay += Time(m_links[link].delay).GetNanoSeconds();
    }
    for (uint32_t sw : path.switches)
    {
        TimeValue pipeline;
        if (m_switches[sw].device &&
            m_switches[sw].device->GetAttributeFailSafe("PipelineDelay", pipeline))
        {
            oneWay += pipeline.Get().GetNanoSeconds();
        }
    }
    // SYN and SYN-ACK, then the data: its first packet crosses every link, the
    // others follow at the pace of the slowest link
    uint64_t first = std::min<uint64_t>(bytes, mss);
    double time = 3 * oneWay;
    uint32_t slowest = path.links.front();
    for (uint32_t link : path.links)
    {
        time += seconds(link, wire(link, first));
        if (seconds(link, wire(link, mss)) > seconds(slowest, wire(slowest, mss)))
        {
            slowest = link;
        }
    }
    uint64_t rest = bytes - first;
    uint64_t full = rest / mss;
    time += full * seconds(slowest, wire(slowest, mss));
    if (rest % mss > 0)
    {
        time += seconds(slowest, wire(slowest, rest % mss));
    }
    return std::llround(time);
}

void
P4Scenario::BuildWorkloads()
{
    if (m_workloads.empty())
    {
        return;
    }
    std::vector<WorkloadFlow> flows;
    for (uint32_t w = 0; w < m_workloads.size(); w++)
    {
        const Workload& workload = m_workloads[w];
        // Its random numbers depend only on seed, run and its place in the list
        Ptr<UniformRandomVariable> sizes = CreateObject<UniformRandomVariable>();
        Ptr<ExponentialRandomVariable> gaps = CreateObject<ExponentialRandomVariable>();
        Ptr<UniformRandomVariable> peers = CreateObject<UniformRandomVariable>();
        sizes->SetStream(WORKLOAD_STREAMS + 4 * w);
        gaps->SetStream(WORKLOAD_STREAMS + 4 * w + 1);
        peers->SetStream(WORKLOAD_STREAMS + 4 * w + 2);
        const double mean = workload.sizes.Mean();
        const uint32_t n = workload.hosts.size();
        const int64_t stop = workload.stop.GetNanoSeconds();

        // Who sends to whom: a sender of random flows, a sender with its peer
        // (permutation), or all hosts at once to one (incast, one "sender")
        std::vector<uint32_t> senders;
        std::vector<uint32_t> peer(n);
        if (workload.pattern == "incast")
        {
            senders.push_back(workload.to);
        }
        else
        {
            senders = workload.hosts;
        }
        if (workload.pattern == "permutation")
        {
            // Sattolo's shuffle: one cycle through all hosts, so none sends to itself
            for (uint32_t k = 0; k < n; k++)
            {
                peer[k] = k;
            }
            for (uint32_t k = n - 1; k > 0; k--)
            {
                std::swap(peer[k], peer[peers->GetInteger(0, k - 1)]);
            }
        }
        // The mean time between two flows of a sender, in ns, for the load of
        // its link (incast: of the link of the host they all go to)
        auto gap = [&](uint32_t host) {
            double bits = DataRate(m_links[m_hosts[host].link].rate).GetBitRate();
            double perSecond = workload.load * bits / (8 * mean);
            if (workload.pattern == "incast")
            {
                perSecond /= n - 1;
            }
            return std::llround(gaps->GetValue(1e9 / perSecond, 0));
        };
        auto size = [&]() {
            return std::max<uint64_t>(P4FlowSender::HEADER_SIZE,
                                      workload.sizes.Sample(sizes->GetValue(0, 1)));
        };

        // Poisson arrivals at each sender, taken in the order of time
        std::vector<int64_t> next(senders.size());
        for (uint32_t s = 0; s < senders.size(); s++)
        {
            next[s] = workload.start.GetNanoSeconds() + gap(senders[s]);
        }
        uint64_t count = 0;
        while (workload.flows == 0 || count < workload.flows)
        {
            uint32_t s = std::min_element(next.begin(), next.end()) - next.begin();
            if (next[s] >= stop)
            {
                break;
            }
            auto add = [&](uint32_t from, uint32_t to) {
                if (workload.flows == 0 || count < workload.flows)
                {
                    flows.push_back({w, from, to, size(), NanoSeconds(next[s]), 0});
                    count++;
                }
            };
            if (workload.pattern == "incast")
            {
                for (uint32_t host : workload.hosts)
                {
                    if (int64_t(host) != workload.to)
                    {
                        add(host, workload.to);
                    }
                }
            }
            else if (workload.pattern == "permutation")
            {
                add(senders[s], workload.hosts[peer[s]]);
            }
            else
            {
                uint32_t other = peers->GetInteger(0, n - 2);
                add(senders[s], workload.hosts[other < s ? other : other + 1]);
            }
            next[s] += gap(senders[s]);
        }
    }
    // All flows in the order they start; a stable sort keeps the workloads in order
    std::stable_sort(flows.begin(), flows.end(), [](const auto& a, const auto& b) {
        return a.start < b.start;
    });

    // The applications: a sender on each host that sends, a receiver for each
    // host and port that gets flows
    std::map<std::pair<uint32_t, uint32_t>, Path> paths;
    std::map<uint32_t, Ptr<P4FlowSender>> senders;
    std::map<std::pair<uint32_t, uint16_t>, Ptr<P4FlowReceiver>> receivers;
    auto install = [this](Ptr<ns3::Application> app, uint32_t host) {
        m_hosts[host].node->AddApplication(app);
        app->SetStartTime(Time(0));
        app->SetStopTime(m_stop);
    };
    for (uint32_t i = 0; i < flows.size(); i++)
    {
        WorkloadFlow& flow = flows[i];
        auto known = paths.find({flow.from, flow.to});
        if (known == paths.end())
        {
            known =
                paths.emplace(std::pair{flow.from, flow.to}, HostPath(flow.from, flow.to)).first;
        }
        flow.idealNs = IdealFlowTime(known->second, flow.size);
        uint16_t port = m_workloads[flow.workload].port;
        Ptr<P4FlowSender>& sender = senders[flow.from];
        if (!sender)
        {
            sender = CreateObject<P4FlowSender>();
            install(sender, flow.from);
        }
        sender->AddFlow({i, Ipv4Address(m_hosts[flow.to].ip.c_str()), port, flow.size, flow.start});
        Ptr<P4FlowReceiver>& receiver = receivers[{flow.to, port}];
        if (!receiver)
        {
            receiver = CreateObject<P4FlowReceiver>();
            receiver->SetPort(port);
            install(receiver, flow.to);
            m_flowReceivers.push_back(receiver);
        }
    }
    m_workloadFlows = flows;
}

void
P4Scenario::BuildOutputs()
{
    namespace fs = std::filesystem;
    if (!m_pcapHosts.empty())
    {
        SwitchedEthernetHelper ethernet;
        for (const auto& name : m_pcapHosts)
        {
            ethernet.EnablePcap((fs::path(m_outputDir) / (name + ".pcap")).string(),
                                m_hosts[FindHost(name)].device,
                                false,
                                true);
            m_outputFiles.push_back(name + ".pcap");
        }
    }
    if (m_flows)
    {
        m_flowLog = std::make_unique<P4ScenarioFlowLog>();
        m_flowLog->streams = !m_streams.empty();
        if (m_int.on)
        {
            m_flowLog->intCollector = Ipv4Address(m_hosts[m_int.collector].ip.c_str()).Get();
            m_flowLog->intPort = m_int.port;
        }
        for (const auto& host : m_hosts)
        {
            Ptr<Ipv4L3Protocol> ipv4 = host.node->GetObject<Ipv4L3Protocol>();
            ipv4->TraceConnectWithoutContext("SendOutgoing",
                                             MakeBoundCallback(&LogSent, m_flowLog.get()));
            ipv4->TraceConnectWithoutContext("LocalDeliver",
                                             MakeBoundCallback(&LogReceived, m_flowLog.get()));
        }
    }
#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
    if (m_queues)
    {
        m_queueLog = std::make_unique<P4ScenarioQueueLog>();
        m_queueLog->rows.resize(m_switches.size());
        const std::pair<const char*, char> traces[] = {{"QueueEnqueue", 'E'},
                                                       {"QueueDequeue", 'D'},
                                                       {"QueueDrop", 'X'}};
        for (uint32_t s = 0; s < m_switches.size(); s++)
        {
            for (const auto& [trace, event] : traces)
            {
                m_queueLog->probes.push_back({m_queueLog.get(), s, event});
                m_switches[s].device->TraceConnectWithoutContext(
                    trace,
                    MakeBoundCallback(&LogQueue, &m_queueLog->probes.back()));
            }
        }
    }
#endif
    BuildSamplers();
}

void
P4Scenario::Run()
{
    if (!m_built)
    {
        Fail("", "Run() needs Build() first");
    }
#ifdef P4SIM_TOOLS_MTP
    if (m_threads > 0)
    {
        P4MtpHelper::Partition(m_lookahead, P4MtpHelper::P2P_AND_ETHERNET_LINKS);
    }
#endif
    Simulator::Stop(m_stop);
    Simulator::Run();
    try
    {
        WriteResults();
        CheckResults();
    }
    catch (...)
    {
        Simulator::Destroy();
        RestoreDefaults();
        throw;
    }
    Simulator::Destroy();
    RestoreDefaults();
}

void
P4Scenario::RestoreDefaults()
{
    // Backwards, so that a default set twice gets its first value
    for (auto it = m_savedDefaults.rbegin(); it != m_savedDefaults.rend(); ++it)
    {
        Config::SetDefault(it->first, *it->second);
    }
    m_savedDefaults.clear();
}

void
P4Scenario::WriteFile(const std::string& name, const std::string& text, bool list)
{
    std::string path = (std::filesystem::path(m_outputDir) / name).string();
    std::ofstream out(path);
    out << text;
    out.close();
    if (!out)
    {
        Fail("output.dir", "cannot write " + path);
    }
    if (list)
    {
        m_outputFiles.push_back(name);
    }
}

void
P4Scenario::WriteResults()
{
    for (uint32_t i = 0; i < m_apps.size(); i++)
    {
        if (m_apps[i].type == "udp-server")
        {
            m_results[i].lost = DynamicCast<UdpServer>(m_appObjects[i])->GetLost();
        }
    }

    WriteFile("scenario.json", m_text);

    Json::Value run(Json::objectValue);
    run["scenario"] = m_name;
    run["p4sim"] = GetP4simVersion();
#ifdef P4SIM_TOOLS_NS3_MINOR
    run["ns3"] =
        P4SIM_TOOLS_NS3_MINOR == 99 ? "development" : "3." + std::to_string(P4SIM_TOOLS_NS3_MINOR);
#endif
    run["seed"] = m_seed;
    run["run"] = Json::UInt64(m_run);
    run["stop_ns"] = Json::Int64(m_stop.GetNanoSeconds());
    run["threads"] = m_threads;
    Json::StreamWriterBuilder writer;
    writer["indentation"] = "  ";
    WriteFile("run.json", Json::writeString(writer, run) + "\n");

    std::ostringstream apps;
    apps << RESULT_COLUMNS.at("apps") << "\n";
    for (uint32_t i = 0; i < m_apps.size(); i++)
    {
        const Application& app = m_apps[i];
        const AppResult& result = m_results[i];
        apps << i << "," << app.type << "," << app.host << "," << app.to << "," << app.port << ","
             << app.start.GetNanoSeconds() << "," << app.stop.GetNanoSeconds() << ","
             << Cell(result.txPackets) << "," << Cell(result.txBytes) << ","
             << Cell(result.rxPackets) << "," << Cell(result.rxBytes) << "," << Cell(result.lost)
             << "\n";
    }
    WriteFile("apps.csv", apps.str());

    if (!m_streams.empty())
    {
        m_streamResults.assign(m_streams.size(), StreamResult());
        for (uint32_t s = 0; s < m_streams.size(); s++)
        {
            StreamResult& result = m_streamResults[s];
            result.txPackets = m_senders[s]->GetSentPackets();
            result.txBytes = m_senders[s]->GetSentBytes();
            result.firstTx = m_senders[s]->GetFirstSentNs();
        }
        // A stream may reach several hosts: their counts add up
        for (const auto& receiver : m_receivers)
        {
            for (const auto& [id, stats] : receiver->GetStats())
            {
                if (id >= m_streamResults.size() || stats.packets == 0)
                {
                    continue;
                }
                StreamResult& result = m_streamResults[id];
                result.delayMin =
                    result.rxPackets ? std::min(result.delayMin, stats.delayMin) : stats.delayMin;
                result.delayMax =
                    result.rxPackets ? std::max(result.delayMax, stats.delayMax) : stats.delayMax;
                result.rxPackets += stats.packets;
                result.rxBytes += stats.bytes;
                result.reordered += stats.reordered;
                result.delaySum += stats.delaySum;
                result.jitterSum += stats.jitterSum;
                result.jitterCount += stats.packets - 1;
                result.lastRx = std::max(result.lastRx, stats.lastRx);
            }
        }
        auto cell = [](bool known, int64_t value) {
            return known ? std::to_string(value) : std::string();
        };
        std::ostringstream streams;
        streams << RESULT_COLUMNS.at("streams") << "\n";
        for (uint32_t s = 0; s < m_streams.size(); s++)
        {
            const Stream& stream = m_streams[s];
            const StreamResult& result = m_streamResults[s];
            bool received = result.rxPackets > 0;
            streams << s << "," << stream.name << "," << stream.from << "," << stream.to << ","
                    << result.txPackets << "," << result.txBytes << "," << result.rxPackets << ","
                    << result.rxBytes << ","
                    << int64_t(result.txPackets) - int64_t(result.rxPackets) << ","
                    << result.reordered << ","
                    << cell(received, received ? result.delaySum / int64_t(result.rxPackets) : 0)
                    << "," << cell(received, result.delayMin) << ","
                    << cell(received, result.delayMax) << ","
                    << cell(result.jitterCount > 0,
                            result.jitterCount ? result.jitterSum / int64_t(result.jitterCount) : 0)
                    << "," << cell(result.firstTx >= 0, result.firstTx) << ","
                    << cell(result.lastRx >= 0, result.lastRx) << "\n";
        }
        WriteFile("streams.csv", streams.str());
    }

    if (!m_workloads.empty())
    {
        m_workloadResults.assign(m_workloadFlows.size(), WorkloadFlowResult());
        for (const auto& receiver : m_flowReceivers)
        {
            for (const auto& [id, received] : receiver->GetReceived())
            {
                if (id < m_workloadResults.size())
                {
                    m_workloadResults[id] = {received.bytes, received.endNs};
                }
            }
        }
        std::ostringstream fct;
        fct << RESULT_COLUMNS.at("fct") << "\n";
        for (uint32_t i = 0; i < m_workloadFlows.size(); i++)
        {
            const WorkloadFlow& flow = m_workloadFlows[i];
            const WorkloadFlowResult& result = m_workloadResults[i];
            const int64_t start = flow.start.GetNanoSeconds();
            fct << i << "," << m_workloads[flow.workload].name << "," << m_hosts[flow.from].name
                << "," << m_hosts[flow.to].name << "," << flow.size << "," << start << ",";
            if (result.endNs >= 0)
            {
                fct << result.endNs << "," << result.endNs - start << "," << flow.idealNs << ","
                    << std::fixed << std::setprecision(3)
                    << double(result.endNs - start) / flow.idealNs << std::defaultfloat;
            }
            else
            {
                fct << ",," << flow.idealNs << ",";
            }
            fct << "," << result.rxBytes << "\n";
        }
        WriteFile("fct.csv", fct.str());
    }

    if (m_flowLog)
    {
        std::map<uint32_t, std::string> hostOf; // IPv4 address => host
        for (const auto& host : m_hosts)
        {
            hostOf[Ipv4Address(host.ip.c_str()).Get()] = host.name;
        }
        // The flows in the order they appeared
        std::vector<std::pair<const P4ScenarioFlowLog::Key*, const P4ScenarioFlowLog::Flow*>>
            ordered(m_flowLog->flows.size());
        for (const auto& [key, flow] : m_flowLog->flows)
        {
            ordered[flow.id - 1] = {&key, &flow};
        }
        auto orEmpty = [](bool known, int64_t value) {
            return known ? std::to_string(value) : std::string();
        };
        std::ostringstream flows;
        flows << RESULT_COLUMNS.at("flows") << "\n";
        for (const auto& [key, flow] : ordered)
        {
            std::string protocol = key->protocol == IP_UDP   ? "udp"
                                   : key->protocol == IP_TCP ? "tcp"
                                                             : std::to_string(key->protocol);
            flows << flow->id << "," << hostOf[key->src] << "," << hostOf[key->dst] << ","
                  << Ipv4Address(key->src) << "," << Ipv4Address(key->dst) << "," << protocol << ","
                  << key->srcPort << "," << key->dstPort << "," << flow->txPackets << ","
                  << flow->txBytes << "," << flow->rxPackets << "," << flow->rxBytes << ","
                  << int64_t(flow->txPackets) - int64_t(flow->rxPackets) << ","
                  << orEmpty(flow->delayed > 0,
                             flow->delayed ? flow->delaySum / int64_t(flow->delayed) : 0)
                  << "," << orEmpty(flow->delayed > 0, flow->delayMin) << ","
                  << orEmpty(flow->delayed > 0, flow->delayMax) << ","
                  << orEmpty(flow->delayed > 1,
                             flow->delayed > 1 ? flow->jitterSum / int64_t(flow->delayed - 1) : 0)
                  << "," << orEmpty(flow->firstTx >= 0, flow->firstTx) << ","
                  << orEmpty(flow->lastRx >= 0, flow->lastRx) << "\n";
        }
        WriteFile("flows.csv", flows.str());
    }

#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
    if (m_queueLog)
    {
        // The events of all switches in the order of time, then of the switches
        struct Event
        {
            int64_t time;
            uint32_t sw;
            const P4ScenarioQueueLog::Row* row;
        };

        std::vector<Event> events;
        for (uint32_t s = 0; s < m_switches.size(); s++)
        {
            for (const auto& row : m_queueLog->rows[s])
            {
                events.push_back({row.time, s, &row});
            }
        }
        std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
            return a.time != b.time ? a.time < b.time : a.sw < b.sw;
        });
        std::ostringstream queues;
        queues << RESULT_COLUMNS.at("queues") << "\n";
        for (const auto& event : events)
        {
            const P4QueueTraceInfo& info = event.row->info;
            queues << event.time << "," << m_switches[event.sw].name << ","
                   << (event.row->event == 'E'   ? "enqueue"
                       : event.row->event == 'D' ? "dequeue"
                                                 : "drop")
                   << "," << info.port << "," << info.queueId << "," << info.bytes << ","
                   << info.queueDepth << "," << info.portBacklog << ","
                   << info.sojourn.GetNanoSeconds() << "," << info.packetId << "," << info.copyId
                   << "\n";
        }
        WriteFile("queues.csv", queues.str());
    }
#endif
    WriteSamples();
    if (m_int.on)
    {
        std::ostringstream rows;
        rows << RESULT_COLUMNS.at("int") << "\n";
        for (const auto& row : m_intRows)
        {
            rows << row << "\n";
        }
        WriteFile("int.csv", rows.str());
    }
}

void
P4Scenario::BuildSamplers()
{
    m_samplers.clear();
    m_samplers.resize(m_switches.size());
    auto sampler = [this](uint32_t sw) -> P4SwitchSampler& {
        if (!m_samplers[sw])
        {
            m_samplers[sw] = std::make_unique<P4SwitchSampler>(m_switches[sw].device);
        }
        return *m_samplers[sw];
    };
    if (m_queueDepth.every.IsStrictlyPositive())
    {
        for (uint32_t sw : m_queueDepth.switches)
        {
            sampler(sw).SampleQueueDepth(m_queueDepth.every);
        }
    }
    for (uint32_t i = 0; i < m_counters.switches.size(); i++)
    {
        sampler(m_counters.switches[i]).SampleCounters(m_counters.every, m_counters.arrays[i]);
    }
    for (uint32_t i = 0; i < m_registers.switches.size(); i++)
    {
        sampler(m_registers.switches[i]).SampleRegisters(m_registers.every, m_registers.arrays[i]);
    }
    for (auto& s : m_samplers)
    {
        if (s)
        {
            s->Start(m_stop);
        }
    }
}

void
P4Scenario::WriteSamples()
{
    // The rows of all switches in the order of time, then of the switches; each
    // sampler gives its rows in the order of time
    auto write = [this](const std::string& file, auto rowsOf, auto text) {
        struct Row
        {
            int64_t time;
            uint32_t sw;
            std::string line;
        };

        std::vector<Row> rows;
        for (uint32_t sw = 0; sw < m_samplers.size(); sw++)
        {
            if (m_samplers[sw])
            {
                for (const auto& row : rowsOf(*m_samplers[sw]))
                {
                    rows.push_back({row.timeNs, sw, text(*m_samplers[sw], row)});
                }
            }
        }
        std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
            return a.time != b.time ? a.time < b.time : a.sw < b.sw;
        });
        std::ostringstream out;
        out << RESULT_COLUMNS.at(file) << "\n";
        for (const auto& row : rows)
        {
            out << row.time << "," << m_switches[row.sw].name << "," << row.line << "\n";
        }
        WriteFile(file + ".csv", out.str());
    };
    if (m_queueDepth.every.IsStrictlyPositive())
    {
        write(
            "queue_depth",
            [](const P4SwitchSampler& s) -> const auto& { return s.GetDepthRows(); },
            [](const P4SwitchSampler&, const P4SwitchSampler::DepthRow& row) {
                return std::to_string(row.port) + "," + std::to_string(row.packets) + "," +
                       std::to_string(row.bytes) + "," + std::to_string(row.maxPackets) + "," +
                       std::to_string(row.maxBytes);
            });
    }
    if (m_counters.every.IsStrictlyPositive())
    {
        write(
            "counters",
            [](const P4SwitchSampler& s) -> const auto& { return s.GetCounterRows(); },
            [](const P4SwitchSampler& s, const P4SwitchSampler::CounterRow& row) {
                return s.GetCounters()[row.array].name + "," + std::to_string(row.index) + "," +
                       std::to_string(row.packets) + "," + std::to_string(row.bytes);
            });
    }
    if (m_registers.every.IsStrictlyPositive())
    {
        write(
            "registers",
            [](const P4SwitchSampler& s) -> const auto& { return s.GetRegisterRows(); },
            [](const P4SwitchSampler& s, const P4SwitchSampler::RegisterRow& row) {
                return s.GetRegisters()[row.array].name + "," + std::to_string(row.index) + "," +
                       row.value;
            });
    }
}

void
P4Scenario::CheckResults()
{
    m_expectResults.clear();
    // Whether a cell has the text, or a number in the range
    auto matches = [](const ExpectValue& value, const std::string& cell) {
        if (value.isText)
        {
            return cell == value.text;
        }
        std::optional<double> number = CellNumber(cell);
        return number.has_value() && (!value.hasMin || *number >= value.min) &&
               (!value.hasMax || *number <= value.max);
    };

    for (const auto& expect : m_expects)
    {
        ExpectResult result;
        result.what = expect.what;
        std::string path = (std::filesystem::path(m_outputDir) / (expect.file + ".csv")).string();
        std::ifstream in(path);
        std::string line;
        if (!in || !std::getline(in, line))
        {
            result.reason = "cannot read " + path;
            m_expectResults.push_back(result);
            continue;
        }
        std::vector<std::string> header = SplitCsv(line);
        auto indexOf = [&header](const std::string& column) {
            return size_t(std::find(header.begin(), header.end(), column) - header.begin());
        };

        // The first row where a check fails, and how many fail
        struct Miss
        {
            uint64_t count{0};
            std::string row;
            std::string cell;
        };

        std::vector<Miss> misses(expect.checks.size());
        std::vector<std::vector<double>> numbers(expect.checks.size()); // for mean, p99, ...
        uint64_t rows = 0;
        uint64_t row = 0;
        while (std::getline(in, line))
        {
            row++;
            std::vector<std::string> cells = SplitCsv(line);
            auto cellOf = [&cells, &indexOf](const std::string& column) {
                size_t at = indexOf(column);
                return at < cells.size() ? cells[at] : std::string();
            };
            bool selected = std::all_of(
                expect.select.begin(),
                expect.select.end(),
                [&](const ExpectValue& value) { return matches(value, cellOf(value.column)); });
            if (!selected)
            {
                continue;
            }
            rows++;
            for (size_t c = 0; c < expect.checks.size(); c++)
            {
                const ExpectValue& check = expect.checks[c];
                std::string cell = check.column.empty() ? "" : cellOf(check.column);
                if (!check.aggregate.empty())
                {
                    if (std::optional<double> number = CellNumber(cell))
                    {
                        numbers[c].push_back(*number);
                    }
                    continue;
                }
                if (!check.column.empty() && !matches(check, cell) && misses[c].count++ == 0)
                {
                    // A row of a file of events or samples by its line, the others by
                    // their first column
                    misses[c].row = header[0] == "time_ns" ? "row " + std::to_string(row)
                                                           : header[0] + " " + cells[0];
                    misses[c].cell = cell;
                }
            }
        }

        std::vector<std::string> reasons;
        for (size_t c = 0; c < expect.checks.size(); c++)
        {
            const ExpectValue& check = expect.checks[c];
            const Miss& miss = misses[c];
            if (check.column.empty())
            {
                if (!matches(check, std::to_string(rows)))
                {
                    reasons.push_back(std::to_string(rows) + (rows == 1 ? " row" : " rows") +
                                      ", expected " + check.text);
                }
            }
            else if (rows == 0)
            {
                std::string none = expect.select.empty() ? "no rows" : "no such rows";
                if (std::find(reasons.begin(), reasons.end(), none) == reasons.end())
                {
                    reasons.push_back(none);
                }
            }
            else if (!check.aggregate.empty())
            {
                // Over the rows with a number in the column
                std::vector<double>& values = numbers[c];
                if (values.empty())
                {
                    reasons.push_back(check.column + " has no numbers for its " + check.aggregate);
                    continue;
                }
                double value = 0;
                if (check.aggregate == "mean" || check.aggregate == "sum")
                {
                    for (double number : values)
                    {
                        value += number;
                    }
                    value /= check.aggregate == "mean" ? values.size() : 1;
                }
                else
                {
                    value = Percentile(values, check.percentile);
                }
                if ((check.hasMin && value < check.min) || (check.hasMax && value > check.max))
                {
                    std::ostringstream shown; // six digits are enough for a message
                    shown << std::setprecision(6) << value;
                    reasons.push_back(check.column + " " + check.aggregate + " is " + shown.str() +
                                      " over " + std::to_string(values.size()) +
                                      (values.size() == 1 ? " row" : " rows") + ", expected " +
                                      check.text);
                }
            }
            else if (miss.count > 0)
            {
                std::string reason =
                    check.column + " is " + (miss.cell.empty() ? "empty" : miss.cell);
                if (rows > 1)
                {
                    reason += " in " + miss.row;
                }
                if (miss.count > 1)
                {
                    reason += " and " + std::to_string(miss.count - 1) + " more " +
                              (miss.count == 2 ? "row" : "rows");
                }
                reasons.push_back(reason + ", expected " + check.text);
            }
        }
        result.holds = reasons.empty();
        result.reason = Join(reasons, "; ");
        m_expectResults.push_back(result);
    }
}

const std::string&
P4Scenario::GetName() const
{
    return m_name;
}

const std::string&
P4Scenario::GetOutputDir() const
{
    return m_outputDir;
}

Time
P4Scenario::GetStopTime() const
{
    return m_stop;
}

uint32_t
P4Scenario::GetThreads() const
{
    return m_threads;
}

const std::string&
P4Scenario::GetRouting() const
{
    return m_routing;
}

const std::vector<P4Scenario::Switch>&
P4Scenario::GetSwitches() const
{
    return m_switches;
}

const std::vector<P4Scenario::Host>&
P4Scenario::GetHosts() const
{
    return m_hosts;
}

const std::vector<P4Scenario::Link>&
P4Scenario::GetLinks() const
{
    return m_links;
}

const std::vector<P4Scenario::Application>&
P4Scenario::GetApplications() const
{
    return m_apps;
}

const std::vector<P4Scenario::AppResult>&
P4Scenario::GetAppResults() const
{
    return m_results;
}

const std::vector<P4Scenario::Stream>&
P4Scenario::GetStreams() const
{
    return m_streams;
}

const std::vector<P4Scenario::StreamResult>&
P4Scenario::GetStreamResults() const
{
    return m_streamResults;
}

const std::vector<P4Scenario::Workload>&
P4Scenario::GetWorkloads() const
{
    return m_workloads;
}

const std::vector<P4Scenario::WorkloadFlow>&
P4Scenario::GetWorkloadFlows() const
{
    return m_workloadFlows;
}

const std::vector<P4Scenario::WorkloadFlowResult>&
P4Scenario::GetWorkloadFlowResults() const
{
    return m_workloadResults;
}

const std::vector<P4Scenario::ExpectResult>&
P4Scenario::GetExpectResults() const
{
    return m_expectResults;
}

const std::vector<std::string>&
P4Scenario::GetOutputFiles() const
{
    return m_outputFiles;
}

std::string
P4Scenario::GetP4simVersion()
{
#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
    return P4SIM_VERSION_STRING;
#else
    return "unknown";
#endif
}

bool
P4Scenario::HasQueueTraces()
{
#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
    return true;
#else
    return false;
#endif
}

bool
P4Scenario::HasUnison()
{
#ifdef P4SIM_TOOLS_MTP
    return true;
#else
    return false;
#endif
}

std::string
P4Scenario::GetToolsDir()
{
    namespace fs = std::filesystem;
    std::error_code error;
#ifdef P4SIM_TOOLS_SOURCE_DIR
    // The folder of this build (CMakeLists.txt passes it to the compiler)
    if (fs::is_directory(P4SIM_TOOLS_SOURCE_DIR, error))
    {
        return P4SIM_TOOLS_SOURCE_DIR;
    }
#endif
    const char* env = std::getenv("P4SIM_TOOLS_DIR");
    if (env != nullptr && fs::is_directory(env, error))
    {
        return env;
    }
    Fail("",
         "cannot find the folder of p4sim-tools (for paths with \"tools:\"); set P4SIM_TOOLS_DIR");
}

} // namespace ns3
