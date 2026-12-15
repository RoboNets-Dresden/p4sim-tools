/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4_TRAFFIC_H
#define P4_TRAFFIC_H

#include "ns3/application.h"
#include "ns3/event-id.h"
#include "ns3/mac48-address.h"
#include "ns3/nstime.h"
#include "ns3/ptr.h"
#include "ns3/traced-callback.h"

#include <cstdint>
#include <map>
#include <vector>

namespace ns3
{

class NetDevice;
class Packet;
class Socket;
class UniformRandomVariable;
class ExponentialRandomVariable;

/**
 * \ingroup p4sim-tools
 * The frames of a stream (doc/scenario.md, key streams): the bytes after the
 * outer Ethernet header, which the device of the host adds, with the fields
 * that change from frame to frame, the lengths and checksums to fill in, zero
 * padding to the size of the frame, and a trailer at its end.
 *
 * The trailer carries the number of the stream, the sequence number of the
 * frame and the time it was sent, so that a P4TrafficReceiver measures loss
 * and delay whatever headers the switches add or remove in between:
 *
 *   stream (32 bits) | sequence (32 bits) | sent, ns (64 bits) | magic "P4ST"
 */
class P4TrafficTemplate
{
  public:
    /// A field that changes from frame to frame: increment, random or list
    struct Field
    {
        /// How the value changes
        enum Kind
        {
            INCREMENT, ///< first, first + 1, ..., last, then first again
            RANDOM,    ///< uniform from first to last
            LIST,      ///< values, in turn
        };

        uint32_t offset{0};           ///< its first bit, from the start of the headers
        uint32_t bits{0};             ///< its width: 1 to 64 bits
        Kind kind{INCREMENT};         ///< how it changes
        uint64_t first{0};            ///< the first or smallest value
        uint64_t last{0};             ///< the last or largest value
        std::vector<uint64_t> values; ///< LIST: the values
    };

    /// An IPv4 header whose total length or checksum each frame gets
    struct Ipv4Fill
    {
        uint32_t offset{0};  ///< its first byte, from the start of the headers
        bool length{true};   ///< fill in the total length
        bool checksum{true}; ///< fill in the header checksum
    };

    /// A UDP header whose length each frame gets
    struct UdpFill
    {
        uint32_t offset{0}; ///< its first byte, from the start of the headers
    };

    static constexpr uint32_t ETHERNET_SIZE = 14; ///< the outer Ethernet header
    static constexpr uint32_t TRAILER_SIZE = 20;  ///< the trailer
    static constexpr uint32_t MAGIC = 0x50345354; ///< "P4ST", the end of the trailer

    uint32_t stream{0};           ///< the number of the stream, in the trailer
    Mac48Address destination;     ///< the destination of the outer Ethernet header
    uint16_t etherType{0};        ///< the EtherType of the outer Ethernet header
    std::vector<uint8_t> headers; ///< the headers after the outer Ethernet header
    uint32_t frameSize{0};        ///< a frame: outer Ethernet header, headers, padding, trailer
    std::vector<Field> fields;    ///< the fields that change
    std::vector<Ipv4Fill> ipv4;   ///< the IPv4 headers to fill in, outer first
    std::vector<UdpFill> udp;     ///< the UDP headers to fill in

    /**
     * \param sequence the number of the frame in the stream, from 0
     * \param sentNs the time it is sent, in nanoseconds
     * \param random for the fields that change at random; may be null without them
     * \return the bytes of the frame after its outer Ethernet header
     */
    std::vector<uint8_t> Frame(uint64_t sequence,
                               int64_t sentNs,
                               Ptr<UniformRandomVariable> random) const;

    /// What a trailer says
    struct Trailer
    {
        uint32_t stream{0};   ///< the number of the stream
        uint32_t sequence{0}; ///< the number of the frame in the stream (modulo 2^32)
        int64_t sentNs{0};    ///< when it was sent
    };

    /**
     * \param packet a frame without its outer Ethernet header, or what follows a
     *        header in it, such as the payload of an IPv4 packet
     * \param trailer gets the trailer, if there is one
     * \return whether \p packet ends with a trailer
     */
    static bool ReadTrailer(Ptr<const Packet> packet, Trailer* trailer);

    /// Write the \p bits low bits of \p value at bit \p offset of \p bytes, most significant first
    static void WriteBits(std::vector<uint8_t>& bytes,
                          uint32_t offset,
                          uint32_t bits,
                          uint64_t value);
};

/**
 * \ingroup p4sim-tools
 * Sends the frames of a P4TrafficTemplate from a host through a packet socket:
 * at a constant interval or with exponential gaps of that mean (Poisson), from
 * its start to its stop or MaxPackets.
 */
class P4TrafficSender : public Application
{
  public:
    /// \return the TypeId
    static TypeId GetTypeId();
    P4TrafficSender();
    ~P4TrafficSender() override;

    /// \param frames the frames to send
    void SetTemplate(const P4TrafficTemplate& frames);
    /// \param device the device of the host that sends them
    void SetDevice(Ptr<NetDevice> device);

    uint64_t GetSentPackets() const; ///< \return the frames sent
    uint64_t GetSentBytes() const;   ///< \return their bytes, outer Ethernet headers included
    int64_t GetFirstSentNs() const;  ///< \return when the first one was sent; -1 for none

    /**
     * \param stream the first stream of random numbers to use
     * \return the streams it used: 2
     */
    int64_t AssignStreams(int64_t stream);

  private:
    void DoDispose() override;
    void StartApplication() override;
    void StopApplication() override;
    void Send(); ///< send a frame and schedule the next one

    P4TrafficTemplate m_frames;                  ///< the frames
    Ptr<NetDevice> m_device;                     ///< the device that sends them
    Ptr<Socket> m_socket;                        ///< its packet socket
    Time m_interval;                             ///< the interval, or the mean gap
    bool m_poisson{false};                       ///< exponential gaps
    uint64_t m_maxPackets{0};                    ///< the most frames to send; 0 for no limit
    Ptr<UniformRandomVariable> m_fields;         ///< for the fields that change at random
    Ptr<ExponentialRandomVariable> m_gaps;       ///< for the Poisson gaps, in seconds
    EventId m_next;                              ///< the next frame
    uint64_t m_sent{0};                          ///< frames sent
    uint64_t m_sentBytes{0};                     ///< their bytes
    int64_t m_firstSent{-1};                     ///< when the first one was sent
    TracedCallback<Ptr<const Packet>> m_txTrace; ///< each frame it sent
};

/**
 * \ingroup p4sim-tools
 * Counts the frames of the streams that reach a host: a packet socket gets
 * every frame for the host, and the trailer says its stream, number and the
 * time it was sent.
 */
class P4TrafficReceiver : public Application
{
  public:
    /// What the host got of a stream
    struct Stats
    {
        uint64_t packets{0};   ///< frames
        uint64_t bytes{0};     ///< their bytes, outer Ethernet headers included
        uint64_t reordered{0}; ///< frames after a later frame of the stream
        int64_t delaySum{0};   ///< the sum of their delays, ns
        int64_t delayMin{0};   ///< the shortest delay
        int64_t delayMax{0};   ///< the longest delay
        int64_t jitterSum{0};  ///< the sum of the differences between consecutive delays
        int64_t lastDelay{0};  ///< the delay of the last frame
        int64_t lastRx{-1};    ///< when the last frame arrived
        uint32_t highest{0};   ///< the highest sequence number so far
    };

    /// \return the TypeId
    static TypeId GetTypeId();
    P4TrafficReceiver();
    ~P4TrafficReceiver() override;

    /// \param device the device of the host
    void SetDevice(Ptr<NetDevice> device);
    /// \return what the host got, by stream
    const std::map<uint32_t, Stats>& GetStats() const;

  private:
    void DoDispose() override;
    void StartApplication() override;
    void StopApplication() override;
    void HandleRead(Ptr<Socket> socket); ///< count the frames the socket got

    Ptr<NetDevice> m_device;                     ///< the device of the host
    Ptr<Socket> m_socket;                        ///< its packet socket
    std::map<uint32_t, Stats> m_stats;           ///< by stream
    TracedCallback<Ptr<const Packet>> m_rxTrace; ///< each frame of a stream it got
};

} // namespace ns3

#endif /* P4_TRAFFIC_H */
