/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#include "p4-traffic.h"

#include "ns3/abort.h"
#include "ns3/boolean.h"
#include "ns3/log.h"
#include "ns3/net-device.h"
#include "ns3/node.h"
#include "ns3/packet-socket-address.h"
#include "ns3/packet-socket-factory.h"
#include "ns3/packet-socket-helper.h"
#include "ns3/packet.h"
#include "ns3/random-variable-stream.h"
#include "ns3/simulator.h"
#include "ns3/socket.h"
#include "ns3/uinteger.h"

#include <algorithm>
#include <cstdlib>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("P4Traffic");

NS_OBJECT_ENSURE_REGISTERED(P4TrafficSender);
NS_OBJECT_ENSURE_REGISTERED(P4TrafficReceiver);

namespace
{

/// A packet socket on \p node, which gets the factory of packet sockets once
Ptr<Socket>
CreatePacketSocket(Ptr<Node> node)
{
    if (!node->GetObject<PacketSocketFactory>())
    {
        PacketSocketHelper().Install(node);
    }
    return Socket::CreateSocket(node, PacketSocketFactory::GetTypeId());
}

/// Append the \p size low bytes of \p value to \p bytes, most significant first
void
Append(std::vector<uint8_t>& bytes, uint64_t value, uint32_t size)
{
    for (uint32_t i = size; i > 0; i--)
    {
        bytes.push_back(uint8_t(value >> (8 * (i - 1))));
    }
}

/// \return the first \p size bytes of \p bytes as a number, most significant first
uint64_t
Read(const uint8_t* bytes, uint32_t size)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < size; i++)
    {
        value = value << 8 | bytes[i];
    }
    return value;
}

} // namespace

// ---------------------------------------------------------------------------
// P4TrafficTemplate
// ---------------------------------------------------------------------------

void
P4TrafficTemplate::WriteBits(std::vector<uint8_t>& bytes,
                             uint32_t offset,
                             uint32_t bits,
                             uint64_t value)
{
    for (uint32_t i = 0; i < bits; i++)
    {
        uint32_t bit = offset + i;
        uint8_t mask = uint8_t(0x80 >> (bit % 8));
        if (value >> (bits - 1 - i) & 1)
        {
            bytes[bit / 8] |= mask;
        }
        else
        {
            bytes[bit / 8] &= uint8_t(~mask);
        }
    }
}

std::vector<uint8_t>
P4TrafficTemplate::Frame(uint64_t sequence, int64_t sentNs, Ptr<UniformRandomVariable> random) const
{
    std::vector<uint8_t> bytes = headers;
    for (const Field& field : fields)
    {
        uint64_t value = 0;
        uint64_t span = field.last - field.first + 1; // 0: all 2^64 values
        switch (field.kind)
        {
        case Field::INCREMENT:
            value = field.first + (span == 0 ? sequence : sequence % span);
            break;
        case Field::RANDOM:
            if (span != 0 && span <= (uint64_t(1) << 32))
            {
                value = field.first + random->GetInteger(0, uint32_t(span - 1));
            }
            else
            {
                uint64_t draw = uint64_t(random->GetInteger(0, UINT32_MAX)) << 32 |
                                random->GetInteger(0, UINT32_MAX);
                value = field.first + (span == 0 ? draw : draw % span);
            }
            break;
        case Field::LIST:
            value = field.values[sequence % field.values.size()];
            break;
        }
        WriteBits(bytes, field.offset, field.bits, value);
    }

    // Zero padding to the size of the frame, then the trailer
    const uint32_t size = frameSize - ETHERNET_SIZE;
    bytes.resize(size - TRAILER_SIZE, 0);
    Append(bytes, stream, 4);
    Append(bytes, uint32_t(sequence), 4);
    Append(bytes, uint64_t(sentNs), 8);
    Append(bytes, MAGIC, 4);

    // The lengths count to the end of the frame; the checksums come last
    for (const UdpFill& header : udp)
    {
        uint32_t length = size - header.offset;
        bytes[header.offset + 4] = uint8_t(length >> 8);
        bytes[header.offset + 5] = uint8_t(length);
    }
    for (const Ipv4Fill& header : ipv4)
    {
        uint8_t* ip = bytes.data() + header.offset;
        if (header.length)
        {
            uint32_t length = size - header.offset;
            ip[2] = uint8_t(length >> 8);
            ip[3] = uint8_t(length);
        }
        if (header.checksum)
        {
            ip[10] = ip[11] = 0;
            uint32_t length = std::min<uint32_t>((ip[0] & 0x0f) * 4, size - header.offset);
            uint32_t sum = 0;
            for (uint32_t i = 0; i + 1 < length; i += 2)
            {
                sum += uint32_t(ip[i]) << 8 | ip[i + 1];
            }
            while (sum >> 16)
            {
                sum = (sum & 0xffff) + (sum >> 16);
            }
            ip[10] = uint8_t(~sum >> 8);
            ip[11] = uint8_t(~sum);
        }
    }
    return bytes;
}

bool
P4TrafficTemplate::ReadTrailer(Ptr<const Packet> packet, Trailer* trailer)
{
    uint32_t size = packet->GetSize();
    if (size < TRAILER_SIZE)
    {
        return false;
    }
    uint8_t bytes[TRAILER_SIZE];
    packet->CreateFragment(size - TRAILER_SIZE, TRAILER_SIZE)->CopyData(bytes, TRAILER_SIZE);
    if (Read(bytes + 16, 4) != MAGIC)
    {
        return false;
    }
    trailer->stream = uint32_t(Read(bytes, 4));
    trailer->sequence = uint32_t(Read(bytes + 4, 4));
    trailer->sentNs = int64_t(Read(bytes + 8, 8));
    return true;
}

// ---------------------------------------------------------------------------
// P4TrafficSender
// ---------------------------------------------------------------------------

TypeId
P4TrafficSender::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::P4TrafficSender")
            .SetParent<Application>()
            .SetGroupName("P4simTools")
            .AddConstructor<P4TrafficSender>()
            .AddAttribute("Interval",
                          "The time between two frames; with Poisson, its mean",
                          TimeValue(MilliSeconds(1)),
                          MakeTimeAccessor(&P4TrafficSender::m_interval),
                          MakeTimeChecker(TimeStep(1)))
            .AddAttribute("Poisson",
                          "Exponential times between the frames, with the mean Interval",
                          BooleanValue(false),
                          MakeBooleanAccessor(&P4TrafficSender::m_poisson),
                          MakeBooleanChecker())
            .AddAttribute("MaxPackets",
                          "The most frames to send; 0 for no limit",
                          UintegerValue(0),
                          MakeUintegerAccessor(&P4TrafficSender::m_maxPackets),
                          MakeUintegerChecker<uint64_t>())
            .AddTraceSource("Tx",
                            "A frame it sent, without its outer Ethernet header",
                            MakeTraceSourceAccessor(&P4TrafficSender::m_txTrace),
                            "ns3::Packet::TracedCallback");
    return tid;
}

P4TrafficSender::P4TrafficSender()
    : m_fields(CreateObject<UniformRandomVariable>()),
      m_gaps(CreateObject<ExponentialRandomVariable>())
{
    NS_LOG_FUNCTION(this);
}

P4TrafficSender::~P4TrafficSender() = default;

void
P4TrafficSender::SetTemplate(const P4TrafficTemplate& frames)
{
    NS_ABORT_MSG_IF(frames.frameSize < P4TrafficTemplate::ETHERNET_SIZE + frames.headers.size() +
                                           P4TrafficTemplate::TRAILER_SIZE,
                    "P4TrafficSender: the frames are smaller than their headers and trailer");
    m_frames = frames;
}

void
P4TrafficSender::SetDevice(Ptr<NetDevice> device)
{
    m_device = device;
}

uint64_t
P4TrafficSender::GetSentPackets() const
{
    return m_sent;
}

uint64_t
P4TrafficSender::GetSentBytes() const
{
    return m_sentBytes;
}

int64_t
P4TrafficSender::GetFirstSentNs() const
{
    return m_firstSent;
}

int64_t
P4TrafficSender::AssignStreams(int64_t stream)
{
    m_fields->SetStream(stream);
    m_gaps->SetStream(stream + 1);
    return 2;
}

void
P4TrafficSender::DoDispose()
{
    m_socket = nullptr;
    m_device = nullptr;
    Application::DoDispose();
}

void
P4TrafficSender::StartApplication()
{
    NS_LOG_FUNCTION(this);
    NS_ABORT_MSG_IF(!m_device, "P4TrafficSender: no device; call SetDevice()");
    m_socket = CreatePacketSocket(GetNode());
    PacketSocketAddress local;
    local.SetSingleDevice(m_device->GetIfIndex());
    local.SetProtocol(m_frames.etherType);
    m_socket->Bind(local);
    m_socket->ShutdownRecv(); // it only sends
    m_next = Simulator::ScheduleNow(&P4TrafficSender::Send, this);
}

void
P4TrafficSender::StopApplication()
{
    NS_LOG_FUNCTION(this);
    m_next.Cancel();
    if (m_socket)
    {
        m_socket->Close();
    }
}

void
P4TrafficSender::Send()
{
    if (m_maxPackets != 0 && m_sent >= m_maxPackets)
    {
        return;
    }
    int64_t now = Simulator::Now().GetNanoSeconds();
    std::vector<uint8_t> bytes = m_frames.Frame(m_sent, now, m_fields);
    Ptr<Packet> packet = Create<Packet>(bytes.data(), bytes.size());
    PacketSocketAddress to;
    to.SetSingleDevice(m_device->GetIfIndex());
    to.SetPhysicalAddress(m_frames.destination);
    to.SetProtocol(m_frames.etherType);
    m_txTrace(packet);
    // A frame counts as sent even if the queue of the host drops it, as in flows.csv
    if (m_socket->SendTo(packet, 0, to) < 0)
    {
        NS_LOG_LOGIC("the device did not take frame " << m_sent);
    }
    if (m_firstSent < 0)
    {
        m_firstSent = now;
    }
    m_sent++;
    m_sentBytes += bytes.size() + P4TrafficTemplate::ETHERNET_SIZE;

    Time gap = m_poisson ? Seconds(m_gaps->GetValue(m_interval.GetSeconds(), 0)) : m_interval;
    m_next = Simulator::Schedule(gap, &P4TrafficSender::Send, this);
}

// ---------------------------------------------------------------------------
// P4TrafficReceiver
// ---------------------------------------------------------------------------

TypeId
P4TrafficReceiver::GetTypeId()
{
    static TypeId tid =
        TypeId("ns3::P4TrafficReceiver")
            .SetParent<Application>()
            .SetGroupName("P4simTools")
            .AddConstructor<P4TrafficReceiver>()
            .AddTraceSource("Rx",
                            "A frame of a stream it got, without its outer Ethernet header",
                            MakeTraceSourceAccessor(&P4TrafficReceiver::m_rxTrace),
                            "ns3::Packet::TracedCallback");
    return tid;
}

P4TrafficReceiver::P4TrafficReceiver() = default;

P4TrafficReceiver::~P4TrafficReceiver() = default;

void
P4TrafficReceiver::SetDevice(Ptr<NetDevice> device)
{
    m_device = device;
}

const std::map<uint32_t, P4TrafficReceiver::Stats>&
P4TrafficReceiver::GetStats() const
{
    return m_stats;
}

void
P4TrafficReceiver::DoDispose()
{
    m_socket = nullptr;
    m_device = nullptr;
    Application::DoDispose();
}

void
P4TrafficReceiver::StartApplication()
{
    NS_LOG_FUNCTION(this);
    NS_ABORT_MSG_IF(!m_device, "P4TrafficReceiver: no device; call SetDevice()");
    m_socket = CreatePacketSocket(GetNode());
    PacketSocketAddress local;
    local.SetSingleDevice(m_device->GetIfIndex());
    local.SetProtocol(0); // every frame for the host
    m_socket->Bind(local);
    m_socket->SetRecvCallback(MakeCallback(&P4TrafficReceiver::HandleRead, this));
}

void
P4TrafficReceiver::StopApplication()
{
    NS_LOG_FUNCTION(this);
    if (m_socket)
    {
        m_socket->SetRecvCallback(MakeNullCallback<void, Ptr<Socket>>());
        m_socket->Close();
    }
}

void
P4TrafficReceiver::HandleRead(Ptr<Socket> socket)
{
    Ptr<Packet> packet;
    while ((packet = socket->Recv()))
    {
        P4TrafficTemplate::Trailer trailer;
        if (!P4TrafficTemplate::ReadTrailer(packet, &trailer))
        {
            continue; // not a frame of a stream
        }
        int64_t now = Simulator::Now().GetNanoSeconds();
        int64_t delay = now - trailer.sentNs;
        Stats& stats = m_stats[trailer.stream];
        if (stats.packets == 0)
        {
            stats.delayMin = stats.delayMax = delay;
            stats.highest = trailer.sequence;
        }
        else
        {
            stats.jitterSum += std::abs(delay - stats.lastDelay);
            stats.delayMin = std::min(stats.delayMin, delay);
            stats.delayMax = std::max(stats.delayMax, delay);
            if (trailer.sequence < stats.highest)
            {
                stats.reordered++;
            }
            else
            {
                stats.highest = trailer.sequence;
            }
        }
        stats.packets++;
        stats.bytes += packet->GetSize() + P4TrafficTemplate::ETHERNET_SIZE;
        stats.delaySum += delay;
        stats.lastDelay = delay;
        stats.lastRx = now;
        m_rxTrace(packet);
    }
}

} // namespace ns3
