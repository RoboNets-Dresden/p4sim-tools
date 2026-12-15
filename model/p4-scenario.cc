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
#include "ns3/switched-ethernet-channel.h"
#include "ns3/switched-ethernet-helper.h"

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
#include <cstdlib>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <json/json.h>
#include <regex>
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
    int64_t now = Simulator::Now().GetNanoSeconds();
    P4ScenarioFlowLog::Flow& flow = log->Get(FlowKey(header, payload));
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

P4Scenario::~P4Scenario() = default;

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
    Fields top(root,
               "",
               {"version",
                "name",
                "description",
                "seed",
                "run",
                "stop",
                "static_arp",
                "requires",
                "link_defaults",
                "switches",
                "hosts",
                "links",
                "applications",
                "parallel",
                "output"});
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

    ParseSwitches(top.Get("switches"));
    ParseHosts(top.Get("hosts"));
    ParseLinks(top.Get("links"),
               top.Has("link_defaults") ? top.Get("link_defaults")
                                        : Json::Value(Json::objectValue));
    ParseApplications(top.Has("applications") ? top.Get("applications")
                                              : Json::Value(Json::arrayValue));
    ParseOutput(top.Has("output") ? top.Get("output") : Json::Value(Json::objectValue));
}

void
P4Scenario::ParseSwitches(const Json::Value& list)
{
    if (!list.isArray() || list.empty())
    {
        Fail("switches", "expected a list of switches, at least one, got " + Kind(list));
    }
    TypeId tid = P4SwitchNetDevice::GetTypeId();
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
        sw.program = ResolvePath(fields.Where("program"), fields.String("program"));
        if (fields.Has("flow_table"))
        {
            sw.flowTable = ResolvePath(fields.Where("flow_table"), fields.String("flow_table"));
        }
        if (fields.Has("attributes"))
        {
            const Json::Value& attributes = fields.Get("attributes");
            std::string where = fields.Where("attributes");
            if (!attributes.isObject())
            {
                Fail(where,
                     "expected a mapping of attribute names to values, got " + Kind(attributes));
            }
            for (const auto& name : attributes.getMemberNames())
            {
                if (name == "JsonPath" || name == "FlowTablePath" || name == "P4SwitchArch")
                {
                    Fail(Key(where, name),
                         "set it with the keys program, flow_table and arch of the switch");
                }
                sw.attributes.emplace_back(
                    name,
                    AttributeText(Key(where, name), tid, name, attributes[name]));
            }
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
    Fields fields(output, "output", {"dir", "pcap", "flows", "queues"});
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
}

std::string
P4Scenario::ResolvePath(const std::string& where, const std::string& path) const
{
    namespace fs = std::filesystem;
    const std::string prefix = "p4sim:";
    fs::path resolved;
    if (path.rfind(prefix, 0) == 0)
    {
        resolved = fs::path(GetP4SimDir()) / path.substr(prefix.size());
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
    BuildNodes();
    BuildLinks();
    BuildAddresses();
    BuildApplications();
    BuildOutputs();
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
P4Scenario::BuildOutputs()
{
    namespace fs = std::filesystem;
    std::error_code error;
    fs::create_directories(m_outputDir, error);
    if (error || !fs::is_directory(m_outputDir))
    {
        Fail("output.dir", "cannot create the folder " + m_outputDir + ": " + error.message());
    }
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
    }
    catch (...)
    {
        Simulator::Destroy();
        throw;
    }
    Simulator::Destroy();
}

void
P4Scenario::WriteFile(const std::string& name, const std::string& text)
{
    std::string path = (std::filesystem::path(m_outputDir) / name).string();
    std::ofstream out(path);
    out << text;
    out.close();
    if (!out)
    {
        Fail("output.dir", "cannot write " + path);
    }
    m_outputFiles.push_back(name);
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
    apps << "app,type,host,to,port,start_ns,stop_ns,tx_packets,tx_bytes,rx_packets,rx_bytes,"
            "lost\n";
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
        flows << "flow,src_host,dst_host,src,dst,protocol,src_port,dst_port,tx_packets,tx_bytes,"
                 "rx_packets,rx_bytes,lost_packets,delay_mean_ns,delay_min_ns,delay_max_ns,"
                 "jitter_mean_ns,first_tx_ns,last_rx_ns\n";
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
        queues << "time_ns,switch,event,port,queue,bytes,queue_depth,port_backlog,sojourn_ns,"
                  "packet,copy\n";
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

} // namespace ns3
