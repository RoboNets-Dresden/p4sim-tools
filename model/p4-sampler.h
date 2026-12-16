/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#ifndef P4_SAMPLER_H
#define P4_SAMPLER_H

#include "ns3/nstime.h"
#include "ns3/ptr.h"

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace ns3
{

class P4SwitchNetDevice;
struct P4QueueTraceInfo;

/**
 * \ingroup p4sim-tools
 *
 * Samples a P4 switch at fixed times of the simulation: the packets that wait
 * at each of its ports, and counters and registers of its P4 program. A sample
 * of a port gives the packets and bytes waiting at that time and the most that
 * waited since the sample before; it follows the queue traces of P4sim
 * (QueueEnqueue, QueueDequeue, QueueDrop). The bytes of a packet are its length
 * as it entered the switch (P4QueueTraceInfo::bytes). Counters and registers
 * are read through P4sim's P4RuntimeApi, as a controller would.
 *
 * The samples are taken at every, 2 × every, ... before a stop time. They are
 * scheduled in the context of the switch's node, so that with Unison they run
 * in the thread of the switch, between its packets.
 */
class P4SwitchSampler
{
  public:
    /// A counter or register array of the program, and the indexes to read
    struct Array
    {
        std::string name;  ///< its name in the program, as in the BMv2 JSON
        uint64_t first{0}; ///< the first index to read
        uint64_t last{0};  ///< the last index to read
    };

    /// A port at a sample
    struct DepthRow
    {
        int64_t timeNs;      ///< the time of the sample
        uint32_t port;       ///< the port
        uint32_t packets;    ///< the packets waiting for it, in all its queues
        uint64_t bytes;      ///< their bytes
        uint32_t maxPackets; ///< the most packets since the sample before
        uint64_t maxBytes;   ///< the most bytes since the sample before
    };

    /// A counter at a sample
    struct CounterRow
    {
        int64_t timeNs;   ///< the time of the sample
        uint32_t array;   ///< the counter, by its place in SampleCounters()
        uint64_t index;   ///< its index
        uint64_t packets; ///< its packets
        uint64_t bytes;   ///< its bytes
    };

    /// A register at a sample
    struct RegisterRow
    {
        int64_t timeNs;    ///< the time of the sample
        uint32_t array;    ///< the register, by its place in SampleRegisters()
        uint64_t index;    ///< its index
        std::string value; ///< its value, in decimal
    };

    /**
     * \param device the switch; its P4 core must exist by the first sample
     */
    explicit P4SwitchSampler(Ptr<P4SwitchNetDevice> device);
    ~P4SwitchSampler();

    P4SwitchSampler(const P4SwitchSampler&) = delete;
    P4SwitchSampler& operator=(const P4SwitchSampler&) = delete;

    /// \return whether this P4sim has the queue traces that SampleQueueDepth() needs
    static bool HasQueueTraces();

    /**
     * Sample the ports. Needs the queue traces (HasQueueTraces()).
     * \param every the time between two samples
     */
    void SampleQueueDepth(Time every);

    /**
     * Sample counters of the program
     * \param every the time between two samples
     * \param counters the counters and their indexes
     */
    void SampleCounters(Time every, std::vector<Array> counters);

    /**
     * Sample registers of the program
     * \param every the time between two samples
     * \param registers the registers and their indexes
     */
    void SampleRegisters(Time every, std::vector<Array> registers);

    /**
     * Schedule the first samples; call it once, before the simulation runs
     * \param stop no sample at or after this time
     */
    void Start(Time stop);

    /// \return the samples of the ports, in the order of time and port
    const std::vector<DepthRow>& GetDepthRows() const;
    /// \return the samples of the counters, in the order of time, counter and index
    const std::vector<CounterRow>& GetCounterRows() const;
    /// \return the samples of the registers, in the order of time, register and index
    const std::vector<RegisterRow>& GetRegisterRows() const;
    /// \return the counters given to SampleCounters()
    const std::vector<Array>& GetCounters() const;
    /// \return the registers given to SampleRegisters()
    const std::vector<Array>& GetRegisters() const;

  private:
    /// QueueEnqueue: a packet entered the queues of a port
    void Enqueued(const P4QueueTraceInfo& info);
    /// QueueDequeue and QueueDrop: a packet left the queues, or did not enter them
    void Left(const P4QueueTraceInfo& info);
    /// Write a sample of the ports and schedule the next
    void SampleDepth();
    /// Read the counters and schedule the next sample
    void ReadCounters();
    /// Read the registers and schedule the next sample
    void ReadRegisters();
    /// Schedule \p method at the next multiple of \p every, if it is before the stop
    void ScheduleNext(Time every, void (P4SwitchSampler::*method)());

    Ptr<P4SwitchNetDevice> m_device;     ///< the switch
    Time m_stop;                         ///< no sample at or after it
    Time m_depthEvery;                   ///< the time between samples of the ports; 0 for none
    Time m_counterEvery;                 ///< the time between samples of the counters
    Time m_registerEvery;                ///< the time between samples of the registers
    std::vector<Array> m_counters;       ///< the counters to read
    std::vector<Array> m_registers;      ///< the registers to read
    std::vector<uint32_t> m_packets;     ///< each port: the packets waiting now
    std::vector<uint64_t> m_bytes;       ///< each port: their bytes
    std::vector<uint32_t> m_mostPackets; ///< each port: the most packets since the sample before
    std::vector<uint64_t> m_mostBytes;   ///< each port: the most bytes since the sample before
    /// The packets in the queues, by BMv2's packet and copy id: their bytes
    std::map<std::pair<uint64_t, uint64_t>, uint32_t> m_waiting;
    std::vector<DepthRow> m_depthRows;       ///< the samples of the ports
    std::vector<CounterRow> m_counterRows;   ///< the samples of the counters
    std::vector<RegisterRow> m_registerRows; ///< the samples of the registers
    /// Held while the sampler lives: a sample scheduled before it was destroyed
    /// does nothing (Unison's ScheduleWithContext gives no event to cancel)
    std::shared_ptr<bool> m_alive{std::make_shared<bool>(true)};
};

} // namespace ns3

#endif /* P4_SAMPLER_H */
