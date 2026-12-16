/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4_WORKLOAD_H
#define P4_WORKLOAD_H

#include "ns3/application.h"
#include "ns3/event-id.h"
#include "ns3/ipv4-address.h"
#include "ns3/nstime.h"
#include "ns3/ptr.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace ns3
{

class Address;
class Socket;

/**
 * \ingroup p4sim-tools
 * A distribution of flow sizes: points of its cumulative distribution
 * function (CDF), bytes and the probability that a flow has at most that many,
 * with straight lines between them. A file of a CDF has one point per line:
 *
 * \code
 * # bytes  probability
 * 1000     0.2
 * 10000    0.8
 * 100000   1
 * \endcode
 *
 * Here 20 % of the flows have 1000 bytes, 60 % between 1000 and 10000 and 20 %
 * between 10000 and 100000. The sizes and the probabilities do not decrease,
 * the probabilities are between 0 and 1, and the last one is 1.
 */
class P4FlowSizeCdf
{
  public:
    /// A point of the CDF
    struct Point
    {
        double bytes;       ///< the size of a flow
        double probability; ///< the probability that a flow has at most that many bytes
    };

    /**
     * \param text the lines of a CDF
     * \return the distribution
     *
     * Throws std::invalid_argument, whose message names the line.
     */
    static P4FlowSizeCdf Parse(const std::string& text);

    /// \return the distribution in which every flow has \p bytes
    static P4FlowSizeCdf Fixed(uint64_t bytes);

    /// \return the mean size, in bytes
    double Mean() const;

    /**
     * \param u a number from 0 to 1, such as a uniform random one
     * \return the size of a flow at probability \p u: 1 byte or more
     */
    uint64_t Sample(double u) const;

    /// \return the points
    const std::vector<Point>& GetPoints() const;

  private:
    std::vector<Point> m_points; ///< the points, by size
};

/**
 * \ingroup p4sim-tools
 * Sends the flows of a host (doc/scenario.md, key workloads): each a TCP
 * connection that opens at its start time, sends its bytes and closes. The
 * first 16 bytes of a flow say its number and size, so that a P4FlowReceiver
 * knows when it has the whole flow:
 *
 *   magic "P4FL" (32 bits) | flow (32 bits) | size in bytes (64 bits)
 *
 * A flow has 16 bytes or more.
 */
class P4FlowSender : public Application
{
  public:
    /// A flow to send
    struct Flow
    {
        uint32_t id{0};    ///< its number
        Ipv4Address to;    ///< the host it goes to
        uint16_t port{0};  ///< the port of its P4FlowReceiver
        uint64_t size{16}; ///< its bytes, 16 or more
        Time start;        ///< when it opens its connection
    };

    static constexpr uint32_t HEADER_SIZE = 16;   ///< the bytes that start a flow
    static constexpr uint32_t MAGIC = 0x50344c46; ///< "P4FL"

    /// \return the TypeId
    static TypeId GetTypeId();
    P4FlowSender();
    ~P4FlowSender() override;

    /// \param flow a flow to send; add the flows before the application starts
    void AddFlow(const Flow& flow);

    /// \return the flows whose connection failed
    uint64_t GetFailedFlows() const;

  private:
    /// A connection that sends a flow
    struct Connection
    {
        uint32_t flow{0}; ///< the flow, its index in m_flows
        uint64_t sent{0}; ///< the bytes given to the socket
    };

    void DoDispose() override;
    void StartApplication() override;
    void StopApplication() override;
    void Open(uint32_t index);                         ///< open the connection of a flow
    void Connected(Ptr<Socket> socket);                ///< its connection is up
    void ConnectionFailed(Ptr<Socket> socket);         ///< its connection failed
    void SendMore(Ptr<Socket> socket, uint32_t space); ///< give the socket more bytes

    std::vector<Flow> m_flows;                ///< the flows
    std::vector<EventId> m_starts;            ///< their starts, after StartApplication()
    std::map<Ptr<Socket>, Connection> m_open; ///< the connections that send
    uint64_t m_failed{0};                     ///< flows whose connection failed
};

/**
 * \ingroup p4sim-tools
 * Receives the flows of P4FlowSenders on a TCP port, and notes for each flow
 * the bytes it got and when it got the last one.
 */
class P4FlowReceiver : public Application
{
  public:
    /// What arrived of a flow
    struct Received
    {
        uint64_t bytes{0}; ///< the bytes of the flow, its first 16 included
        int64_t endNs{-1}; ///< when its last byte arrived; -1 before
    };

    /// \return the TypeId
    static TypeId GetTypeId();
    P4FlowReceiver();
    ~P4FlowReceiver() override;

    /// \param port the TCP port to listen on
    void SetPort(uint16_t port);

    /// \return what arrived, by flow
    const std::map<uint32_t, Received>& GetReceived() const;

  private:
    /// A connection that a sender opened
    struct Connection
    {
        uint8_t header[P4FlowSender::HEADER_SIZE]{}; ///< the first bytes of the flow
        uint32_t headerBytes{0};                     ///< of them, those that arrived
        bool known{false};                           ///< the header said its flow and size
        uint32_t flow{0};                            ///< the flow
        uint64_t size{0};                            ///< its size
    };

    void DoDispose() override;
    void StartApplication() override;
    void StopApplication() override;
    void Accept(Ptr<Socket> socket, const Address& from); ///< a sender opened a connection
    void Read(Ptr<Socket> socket);                        ///< bytes arrived
    void Closed(Ptr<Socket> socket);                      ///< a connection closed

    uint16_t m_port{0};                       ///< the port
    Ptr<Socket> m_socket;                     ///< the socket that listens
    std::map<Ptr<Socket>, Connection> m_open; ///< the connections
    std::map<uint32_t, Received> m_received;  ///< by flow
};

} // namespace ns3

#endif /* P4_WORKLOAD_H */
