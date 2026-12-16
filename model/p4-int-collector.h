/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4_INT_COLLECTOR_H
#define P4_INT_COLLECTOR_H

#include "ns3/application.h"
#include "ns3/ipv4-address.h"
#include "ns3/traced-callback.h"

#include <cstdint>
#include <vector>

namespace ns3
{

class Packet;
class Socket;

/**
 * \ingroup p4sim-tools
 *
 * Receives the INT reports of p4/ipv4-router-int (doc/scenario.md, key int)
 * on a UDP port and reads them. A report is a UDP datagram whose payload is the
 * packet as it reached the INT sink, cut after its INT headers: Ethernet, IPv4,
 * UDP, the INT shim header, the INT-MD header and the metadata stack, 16 bytes
 * per hop for the instructions 0xF000 (switch ID, ingress and egress port, hop
 * latency, queue ID, queue occupancy). The trace Report gives each report that
 * it can read; GetMalformed() counts the others.
 */
class P4IntCollector : public Application
{
  public:
    /// The metadata of one switch
    struct Hop
    {
        uint32_t switchId{0};       ///< the switch ID its table int_switch_id gave
        uint16_t ingressPort{0};    ///< the port the packet came in on
        uint16_t egressPort{0};     ///< the port it left on
        uint32_t hopLatency{0};     ///< from its ingress to its egress, ns
        uint8_t queueId{0};         ///< its queue
        uint32_t queueOccupancy{0}; ///< the packets that stayed in the queue
    };

    /// What a report says about a packet
    struct Report
    {
        Ipv4Address source;          ///< the addresses of the packet
        Ipv4Address destination;     ///<
        uint16_t sourcePort{0};      ///< its UDP ports
        uint16_t destinationPort{0}; ///<
        uint8_t remainingHops{0};    ///< Remaining Hop Count at the sink
        /// The E bit: a switch found Remaining Hop Count at 0 and added nothing;
        /// the sink then added nothing either
        bool exceeded{false};
        std::vector<Hop> hops; ///< from the INT source to the last that added its metadata
    };

    /**
     * The signature of the trace Report
     * \param report what a report says
     */
    typedef void (*ReportCallback)(const Report& report);

    /// \return the TypeId
    static TypeId GetTypeId();
    P4IntCollector();
    ~P4IntCollector() override;

    /**
     * Read a report
     * \param payload the UDP payload of the report
     * \param report what it says
     * \return whether it is a report of INT-MD over UDP with the instructions 0xF000
     */
    static bool Read(Ptr<const Packet> payload, Report* report);

    /// \return the reports it received
    uint64_t GetReports() const;
    /// \return the datagrams it received that were no report it can read
    uint64_t GetMalformed() const;

  private:
    void DoDispose() override;
    void StartApplication() override;
    void StopApplication() override;
    void HandleRead(Ptr<Socket> socket); ///< read the reports the socket got

    uint16_t m_port{0};                     ///< the UDP port of the reports
    Ptr<Socket> m_socket;                   ///< its socket
    uint64_t m_reports{0};                  ///< the reports
    uint64_t m_malformed{0};                ///< the datagrams that were no report
    TracedCallback<const Report&> m_report; ///< each report
};

} // namespace ns3

#endif /* P4_INT_COLLECTOR_H */
