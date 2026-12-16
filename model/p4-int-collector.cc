/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#include "p4-int-collector.h"

#include "ns3/inet-socket-address.h"
#include "ns3/log.h"
#include "ns3/packet.h"
#include "ns3/socket.h"
#include "ns3/udp-socket-factory.h"
#include "ns3/uinteger.h"

#include <algorithm>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("P4IntCollector");

NS_OBJECT_ENSURE_REGISTERED(P4IntCollector);

namespace
{
constexpr uint32_t ETHERNET = 14;
constexpr uint32_t IPV4 = 20;
constexpr uint32_t UDP = 8;
constexpr uint32_t SHIM = 4;
constexpr uint32_t INT_MD = 12;
constexpr uint32_t HOP = 16;
constexpr uint16_t INSTRUCTIONS = 0xF000;

/// \return the big-endian number of \p size bytes at \p at
uint32_t
Number(const uint8_t* at, uint32_t size)
{
    uint32_t value = 0;
    for (uint32_t i = 0; i < size; i++)
    {
        value = value << 8 | at[i];
    }
    return value;
}
} // namespace

TypeId
P4IntCollector::GetTypeId()
{
    static TypeId tid = TypeId("ns3::P4IntCollector")
                            .SetParent<Application>()
                            .SetGroupName("P4simTools")
                            .AddConstructor<P4IntCollector>()
                            .AddAttribute("Port",
                                          "The UDP port of the reports",
                                          UintegerValue(32766),
                                          MakeUintegerAccessor(&P4IntCollector::m_port),
                                          MakeUintegerChecker<uint16_t>())
                            .AddTraceSource("Report",
                                            "A report it received",
                                            MakeTraceSourceAccessor(&P4IntCollector::m_report),
                                            "ns3::P4IntCollector::ReportCallback");
    return tid;
}

P4IntCollector::P4IntCollector() = default;

P4IntCollector::~P4IntCollector() = default;

bool
P4IntCollector::Read(Ptr<const Packet> payload, Report* report)
{
    const uint32_t size = payload->GetSize();
    const uint32_t headers = ETHERNET + IPV4 + UDP + SHIM + INT_MD;
    if (size < headers)
    {
        return false;
    }
    std::vector<uint8_t> bytes(size);
    payload->CopyData(bytes.data(), size);
    const uint8_t* ipv4 = bytes.data() + ETHERNET;
    const uint8_t* udp = ipv4 + IPV4;
    const uint8_t* shim = udp + UDP;
    const uint8_t* md = shim + SHIM;
    // IPv4 without options, UDP; shim of INT-MD; INT-MD version 2
    if (Number(bytes.data() + 12, 2) != 0x0800 || ipv4[0] != 0x45 || ipv4[9] != 17 ||
        shim[0] >> 4 != 1 || md[0] >> 4 != 2)
    {
        return false;
    }
    const uint32_t words = shim[1]; // the INT-MD header and the stack
    const uint32_t hopWords = md[2] & 0x1F;
    if (words < INT_MD / 4 || hopWords != HOP / 4 || Number(md + 4, 2) != INSTRUCTIONS ||
        (words * 4 - INT_MD) % HOP != 0 || size < ETHERNET + IPV4 + UDP + SHIM + words * 4)
    {
        return false;
    }
    report->source = Ipv4Address(Number(ipv4 + 12, 4));
    report->destination = Ipv4Address(Number(ipv4 + 16, 4));
    report->sourcePort = Number(udp, 2);
    report->destinationPort = Number(udp + 2, 2);
    report->exceeded = (md[0] >> 2) & 1;
    report->remainingHops = md[3];
    report->hops.clear();
    // The stack: the last switch first
    for (const uint8_t* hop = md + INT_MD; hop < md + words * 4; hop += HOP)
    {
        report->hops.push_back({Number(hop, 4),
                                uint16_t(Number(hop + 4, 2)),
                                uint16_t(Number(hop + 6, 2)),
                                Number(hop + 8, 4),
                                hop[12],
                                Number(hop + 13, 3)});
    }
    std::reverse(report->hops.begin(), report->hops.end());
    return true;
}

uint64_t
P4IntCollector::GetReports() const
{
    return m_reports;
}

uint64_t
P4IntCollector::GetMalformed() const
{
    return m_malformed;
}

void
P4IntCollector::DoDispose()
{
    m_socket = nullptr;
    Application::DoDispose();
}

void
P4IntCollector::StartApplication()
{
    m_socket = Socket::CreateSocket(GetNode(), UdpSocketFactory::GetTypeId());
    m_socket->Bind(InetSocketAddress(Ipv4Address::GetAny(), m_port));
    m_socket->SetRecvCallback(MakeCallback(&P4IntCollector::HandleRead, this));
}

void
P4IntCollector::StopApplication()
{
    if (m_socket)
    {
        m_socket->Close();
        m_socket->SetRecvCallback(MakeNullCallback<void, Ptr<Socket>>());
    }
}

void
P4IntCollector::HandleRead(Ptr<Socket> socket)
{
    Ptr<Packet> packet;
    Report report;
    while ((packet = socket->Recv()))
    {
        if (Read(packet, &report))
        {
            m_reports++;
            m_report(report);
        }
        else
        {
            NS_LOG_WARN("not an INT report of " << packet->GetSize() << " bytes");
            m_malformed++;
        }
    }
}

} // namespace ns3
