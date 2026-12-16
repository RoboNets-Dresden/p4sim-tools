/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#include "p4-workload.h"

#include "ns3/abort.h"
#include "ns3/inet-socket-address.h"
#include "ns3/log.h"
#include "ns3/node.h"
#include "ns3/packet.h"
#include "ns3/simulator.h"
#include "ns3/socket.h"
#include "ns3/tcp-socket-factory.h"

#include <algorithm>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("P4Workload");

NS_OBJECT_ENSURE_REGISTERED(P4FlowSender);
NS_OBJECT_ENSURE_REGISTERED(P4FlowReceiver);

namespace
{

/// Write the \p size low bytes of \p value at \p bytes, most significant first
void
WriteBigEndian(uint8_t* bytes, uint64_t value, uint32_t size)
{
    for (uint32_t i = 0; i < size; i++)
    {
        bytes[i] = value >> (8 * (size - 1 - i)) & 0xff;
    }
}

/// \return the \p size bytes at \p bytes as a number, most significant first
uint64_t
ReadBigEndian(const uint8_t* bytes, uint32_t size)
{
    uint64_t value = 0;
    for (uint32_t i = 0; i < size; i++)
    {
        value = value << 8 | bytes[i];
    }
    return value;
}

} // namespace

P4FlowSizeCdf
P4FlowSizeCdf::Parse(const std::string& text)
{
    P4FlowSizeCdf cdf;
    std::istringstream lines(text);
    uint32_t number = 0;
    for (std::string line; std::getline(lines, line);)
    {
        number++;
        auto hash = line.find('#');
        if (hash != std::string::npos)
        {
            line.erase(hash);
        }
        std::istringstream words(line);
        std::vector<std::string> cells;
        for (std::string word; words >> word;)
        {
            cells.push_back(word);
        }
        if (cells.empty())
        {
            continue;
        }
        auto fail = [number](const std::string& what) {
            throw std::invalid_argument("line " + std::to_string(number) + ": " + what);
        };
        if (cells.size() != 2)
        {
            fail("expected bytes and a probability, got " + std::to_string(cells.size()) +
                 " values");
        }
        Point point{};
        for (uint32_t c = 0; c < 2; c++)
        {
            char* end = nullptr;
            double value = std::strtod(cells[c].c_str(), &end);
            if (*end != '\0' || !std::isfinite(value))
            {
                fail("\"" + cells[c] + "\" is not a number");
            }
            (c == 0 ? point.bytes : point.probability) = value;
        }
        if (point.bytes < 0)
        {
            fail("a size is 0 or more, got " + cells[0]);
        }
        if (point.probability < 0 || point.probability > 1)
        {
            fail("a probability is between 0 and 1, got " + cells[1]);
        }
        if (!cdf.m_points.empty())
        {
            const Point& last = cdf.m_points.back();
            if (point.bytes < last.bytes)
            {
                fail("the size is below the one before");
            }
            if (point.probability < last.probability)
            {
                fail("the probability is below the one before");
            }
        }
        cdf.m_points.push_back(point);
    }
    if (cdf.m_points.empty())
    {
        throw std::invalid_argument("no points: expected lines of bytes and a probability");
    }
    if (cdf.m_points.back().probability != 1)
    {
        throw std::invalid_argument("the last probability is not 1");
    }
    return cdf;
}

P4FlowSizeCdf
P4FlowSizeCdf::Fixed(uint64_t bytes)
{
    P4FlowSizeCdf cdf;
    cdf.m_points.push_back({double(bytes), 1});
    return cdf;
}

double
P4FlowSizeCdf::Mean() const
{
    // The first point holds its probability; between two points the sizes are uniform
    double mean = m_points.front().bytes * m_points.front().probability;
    for (size_t i = 1; i < m_points.size(); i++)
    {
        mean += (m_points[i].probability - m_points[i - 1].probability) *
                (m_points[i].bytes + m_points[i - 1].bytes) / 2;
    }
    return mean;
}

uint64_t
P4FlowSizeCdf::Sample(double u) const
{
    double bytes = m_points.back().bytes;
    for (size_t i = 0; i < m_points.size(); i++)
    {
        if (u <= m_points[i].probability)
        {
            if (i == 0)
            {
                bytes = m_points[0].bytes;
            }
            else
            {
                const Point& a = m_points[i - 1];
                const Point& b = m_points[i];
                double part = b.probability > a.probability
                                  ? (u - a.probability) / (b.probability - a.probability)
                                  : 1;
                bytes = a.bytes + part * (b.bytes - a.bytes);
            }
            break;
        }
    }
    return std::max<uint64_t>(1, std::llround(bytes));
}

const std::vector<P4FlowSizeCdf::Point>&
P4FlowSizeCdf::GetPoints() const
{
    return m_points;
}

TypeId
P4FlowSender::GetTypeId()
{
    static TypeId tid = TypeId("ns3::P4FlowSender")
                            .SetParent<Application>()
                            .SetGroupName("P4simTools")
                            .AddConstructor<P4FlowSender>();
    return tid;
}

P4FlowSender::P4FlowSender() = default;

P4FlowSender::~P4FlowSender() = default;

void
P4FlowSender::AddFlow(const Flow& flow)
{
    NS_ABORT_MSG_IF(flow.size < HEADER_SIZE, "a flow has at least " << HEADER_SIZE << " bytes");
    m_flows.push_back(flow);
}

uint64_t
P4FlowSender::GetFailedFlows() const
{
    return m_failed;
}

void
P4FlowSender::DoDispose()
{
    for (auto& [socket, connection] : m_open)
    {
        socket->SetSendCallback(MakeNullCallback<void, Ptr<Socket>, uint32_t>());
    }
    m_open.clear();
    Application::DoDispose();
}

void
P4FlowSender::StartApplication()
{
    for (uint32_t i = 0; i < m_flows.size(); i++)
    {
        Time delay = std::max(m_flows[i].start - Simulator::Now(), Time(0));
        m_starts.push_back(Simulator::Schedule(delay, &P4FlowSender::Open, this, i));
    }
}

void
P4FlowSender::StopApplication()
{
    for (auto& start : m_starts)
    {
        Simulator::Cancel(start);
    }
    m_starts.clear();
}

void
P4FlowSender::Open(uint32_t index)
{
    const Flow& flow = m_flows[index];
    NS_LOG_INFO("flow " << flow.id << ": " << flow.size << " bytes to " << flow.to << ":"
                        << flow.port);
    Ptr<Socket> socket = Socket::CreateSocket(GetNode(), TcpSocketFactory::GetTypeId());
    if (socket->Bind() == -1)
    {
        m_failed++;
        return;
    }
    m_open[socket] = Connection{index, 0};
    socket->SetConnectCallback(MakeCallback(&P4FlowSender::Connected, this),
                               MakeCallback(&P4FlowSender::ConnectionFailed, this));
    socket->SetSendCallback(MakeCallback(&P4FlowSender::SendMore, this));
    socket->Connect(InetSocketAddress(flow.to, flow.port));
    socket->ShutdownRecv();
}

void
P4FlowSender::Connected(Ptr<Socket> socket)
{
    SendMore(socket, socket->GetTxAvailable());
}

void
P4FlowSender::ConnectionFailed(Ptr<Socket> socket)
{
    m_failed++;
    socket->SetSendCallback(MakeNullCallback<void, Ptr<Socket>, uint32_t>());
    m_open.erase(socket);
}

void
P4FlowSender::SendMore(Ptr<Socket> socket, uint32_t /* space */)
{
    auto it = m_open.find(socket);
    if (it == m_open.end())
    {
        return;
    }
    Connection& connection = it->second;
    const Flow& flow = m_flows[connection.flow];
    while (connection.sent < flow.size)
    {
        uint32_t space = socket->GetTxAvailable();
        if (space == 0)
        {
            return; // more when the socket has room
        }
        uint64_t chunk = std::min<uint64_t>(flow.size - connection.sent, space);
        Ptr<Packet> packet;
        if (connection.sent < HEADER_SIZE)
        {
            // The header of the flow, then zeros
            uint8_t header[HEADER_SIZE];
            WriteBigEndian(header, MAGIC, 4);
            WriteBigEndian(header + 4, flow.id, 4);
            WriteBigEndian(header + 8, flow.size, 8);
            uint32_t part = std::min<uint64_t>(chunk, HEADER_SIZE - connection.sent);
            packet = Create<Packet>(header + connection.sent, part);
            if (chunk > part)
            {
                packet->AddAtEnd(Create<Packet>(chunk - part));
            }
        }
        else
        {
            packet = Create<Packet>(chunk);
        }
        int sent = socket->Send(packet);
        if (sent <= 0)
        {
            return; // the socket did not take it: try again when it has room
        }
        connection.sent += sent;
    }
    // All of the flow is in the socket: TCP sends it, then closes the connection
    socket->SetSendCallback(MakeNullCallback<void, Ptr<Socket>, uint32_t>());
    socket->Close();
    m_open.erase(it);
}

TypeId
P4FlowReceiver::GetTypeId()
{
    static TypeId tid = TypeId("ns3::P4FlowReceiver")
                            .SetParent<Application>()
                            .SetGroupName("P4simTools")
                            .AddConstructor<P4FlowReceiver>();
    return tid;
}

P4FlowReceiver::P4FlowReceiver() = default;

P4FlowReceiver::~P4FlowReceiver() = default;

void
P4FlowReceiver::SetPort(uint16_t port)
{
    m_port = port;
}

const std::map<uint32_t, P4FlowReceiver::Received>&
P4FlowReceiver::GetReceived() const
{
    return m_received;
}

void
P4FlowReceiver::DoDispose()
{
    m_socket = nullptr;
    m_open.clear();
    Application::DoDispose();
}

void
P4FlowReceiver::StartApplication()
{
    m_socket = Socket::CreateSocket(GetNode(), TcpSocketFactory::GetTypeId());
    NS_ABORT_MSG_IF(m_socket->Bind(InetSocketAddress(Ipv4Address::GetAny(), m_port)) == -1,
                    "P4FlowReceiver: cannot listen on TCP port " << m_port);
    m_socket->Listen();
    m_socket->SetAcceptCallback(MakeNullCallback<bool, Ptr<Socket>, const Address&>(),
                                MakeCallback(&P4FlowReceiver::Accept, this));
}

void
P4FlowReceiver::StopApplication()
{
    if (m_socket)
    {
        m_socket->Close();
        m_socket->SetAcceptCallback(MakeNullCallback<bool, Ptr<Socket>, const Address&>(),
                                    MakeNullCallback<void, Ptr<Socket>, const Address&>());
    }
}

void
P4FlowReceiver::Accept(Ptr<Socket> socket, const Address& /* from */)
{
    m_open[socket] = Connection();
    socket->SetRecvCallback(MakeCallback(&P4FlowReceiver::Read, this));
    socket->SetCloseCallbacks(MakeCallback(&P4FlowReceiver::Closed, this),
                              MakeCallback(&P4FlowReceiver::Closed, this));
}

void
P4FlowReceiver::Read(Ptr<Socket> socket)
{
    Connection& connection = m_open[socket];
    while (Ptr<Packet> packet = socket->Recv())
    {
        uint32_t size = packet->GetSize();
        if (size == 0)
        {
            break;
        }
        uint32_t data = size;
        if (connection.headerBytes < P4FlowSender::HEADER_SIZE)
        {
            // The header comes first; it may arrive in pieces
            uint32_t part = std::min(size, P4FlowSender::HEADER_SIZE - connection.headerBytes);
            uint8_t bytes[P4FlowSender::HEADER_SIZE];
            packet->CopyData(bytes, part);
            std::copy(bytes, bytes + part, connection.header + connection.headerBytes);
            connection.headerBytes += part;
            data -= part;
            if (connection.headerBytes == P4FlowSender::HEADER_SIZE &&
                ReadBigEndian(connection.header, 4) == P4FlowSender::MAGIC)
            {
                connection.known = true;
                connection.flow = ReadBigEndian(connection.header + 4, 4);
                connection.size = ReadBigEndian(connection.header + 8, 8);
                data += P4FlowSender::HEADER_SIZE; // count the header now
            }
        }
        if (!connection.known)
        {
            continue;
        }
        Received& received = m_received[connection.flow];
        received.bytes += data;
        if (received.endNs < 0 && received.bytes >= connection.size)
        {
            NS_LOG_INFO("flow " << connection.flow << ": all " << connection.size
                                << " bytes arrived");
            received.endNs = Simulator::Now().GetNanoSeconds();
        }
    }
}

void
P4FlowReceiver::Closed(Ptr<Socket> socket)
{
    m_open.erase(socket);
}

} // namespace ns3
