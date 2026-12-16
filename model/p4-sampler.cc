/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

#include "p4-sampler.h"

#include "ns3/abort.h"
#include "ns3/log.h"
#include "ns3/node.h"
#include "ns3/p4-switch-core.h"
#include "ns3/p4-switch-net-device.h"
#include "ns3/simulator.h"

// P4sim's version header came with the queue traces of the switches
#if __has_include("ns3/p4sim-version.h")
#include "ns3/p4sim-version.h"
#define P4SIM_TOOLS_HAVE_QUEUE_TRACES 1
#endif

#include "ns3/p4-runtime-api.h" // last: it undefines the LOG_ macros of BMv2

#include <algorithm>
#include <sstream>

namespace ns3
{

NS_LOG_COMPONENT_DEFINE("P4SwitchSampler");

P4SwitchSampler::P4SwitchSampler(Ptr<P4SwitchNetDevice> device)
    : m_device(device)
{
}

P4SwitchSampler::~P4SwitchSampler() = default;

bool
P4SwitchSampler::HasQueueTraces()
{
#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
    return true;
#else
    return false;
#endif
}

void
P4SwitchSampler::SampleQueueDepth(Time every)
{
    NS_ABORT_MSG_IF(!every.IsStrictlyPositive(), "P4SwitchSampler: the time between samples is 0");
#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
    m_depthEvery = every;
    const uint32_t ports = m_device->GetNPorts();
    m_packets.assign(ports, 0);
    m_bytes.assign(ports, 0);
    m_mostPackets.assign(ports, 0);
    m_mostBytes.assign(ports, 0);
    m_device->TraceConnectWithoutContext("QueueEnqueue",
                                         MakeCallback(&P4SwitchSampler::Enqueued, this));
    m_device->TraceConnectWithoutContext("QueueDequeue",
                                         MakeCallback(&P4SwitchSampler::Left, this));
    m_device->TraceConnectWithoutContext("QueueDrop", MakeCallback(&P4SwitchSampler::Left, this));
#else
    NS_ABORT_MSG("P4SwitchSampler: this P4sim has no queue traces");
#endif
}

void
P4SwitchSampler::SampleCounters(Time every, std::vector<Array> counters)
{
    NS_ABORT_MSG_IF(!every.IsStrictlyPositive(), "P4SwitchSampler: the time between samples is 0");
    m_counterEvery = every;
    m_counters = std::move(counters);
}

void
P4SwitchSampler::SampleRegisters(Time every, std::vector<Array> registers)
{
    NS_ABORT_MSG_IF(!every.IsStrictlyPositive(), "P4SwitchSampler: the time between samples is 0");
    m_registerEvery = every;
    m_registers = std::move(registers);
}

void
P4SwitchSampler::Start(Time stop)
{
    m_stop = stop;
    if (m_depthEvery.IsStrictlyPositive())
    {
        ScheduleNext(m_depthEvery, &P4SwitchSampler::SampleDepth);
    }
    if (m_counterEvery.IsStrictlyPositive() && !m_counters.empty())
    {
        ScheduleNext(m_counterEvery, &P4SwitchSampler::ReadCounters);
    }
    if (m_registerEvery.IsStrictlyPositive() && !m_registers.empty())
    {
        ScheduleNext(m_registerEvery, &P4SwitchSampler::ReadRegisters);
    }
}

void
P4SwitchSampler::ScheduleNext(Time every, void (P4SwitchSampler::*method)())
{
    // The next multiple of every, so that the samples do not drift
    const int64_t step = every.GetTimeStep();
    const Time now = Simulator::Now();
    const Time next = TimeStep((now.GetTimeStep() / step + 1) * step);
    if (next >= m_stop)
    {
        return;
    }
    // In the context of the switch: the thread of the switch with Unison
    std::weak_ptr<bool> alive = m_alive;
    Simulator::ScheduleWithContext(m_device->GetNode()->GetId(),
                                   next - now,
                                   [this, alive, method]() {
                                       if (alive.lock())
                                       {
                                           (this->*method)();
                                       }
                                   });
}

#ifdef P4SIM_TOOLS_HAVE_QUEUE_TRACES
void
P4SwitchSampler::Enqueued(const P4QueueTraceInfo& info)
{
    if (info.port < m_packets.size())
    {
        m_waiting[{info.packetId, info.copyId}] = info.bytes;
        m_packets[info.port] = info.portBacklog;
        m_bytes[info.port] += info.bytes;
        m_mostPackets[info.port] = std::max(m_mostPackets[info.port], info.portBacklog);
        m_mostBytes[info.port] = std::max(m_mostBytes[info.port], m_bytes[info.port]);
    }
}

void
P4SwitchSampler::Left(const P4QueueTraceInfo& info)
{
    if (info.port < m_packets.size())
    {
        m_packets[info.port] = info.portBacklog;
        // A packet dropped as it arrived was not in the queues
        auto packet = m_waiting.find({info.packetId, info.copyId});
        if (packet != m_waiting.end())
        {
            m_bytes[info.port] -= packet->second;
            m_waiting.erase(packet);
        }
    }
}
#else
void
P4SwitchSampler::Enqueued(const P4QueueTraceInfo& /* info */)
{
}

void
P4SwitchSampler::Left(const P4QueueTraceInfo& /* info */)
{
}
#endif

void
P4SwitchSampler::SampleDepth()
{
    const int64_t now = Simulator::Now().GetNanoSeconds();
    for (uint32_t port = 0; port < m_packets.size(); port++)
    {
        m_depthRows.push_back(
            {now, port, m_packets[port], m_bytes[port], m_mostPackets[port], m_mostBytes[port]});
        m_mostPackets[port] = m_packets[port];
        m_mostBytes[port] = m_bytes[port];
    }
    ScheduleNext(m_depthEvery, &P4SwitchSampler::SampleDepth);
}

void
P4SwitchSampler::ReadCounters()
{
    P4SwitchCore* core = m_device->GetCore();
    NS_ABORT_MSG_IF(core == nullptr, "P4SwitchSampler: the switch has no P4 core to read");
    P4RuntimeApi api(*core);
    const int64_t now = Simulator::Now().GetNanoSeconds();
    for (uint32_t a = 0; a < m_counters.size(); a++)
    {
        const Array& counter = m_counters[a];
        for (uint64_t index = counter.first; index <= counter.last; index++)
        {
            bm::MatchTableAbstract::counter_value_t bytes = 0;
            bm::MatchTableAbstract::counter_value_t packets = 0;
            NS_ABORT_MSG_IF(api.ReadCounter(counter.name, index, &bytes, &packets) != 0,
                            "P4SwitchSampler: cannot read counter " << counter.name << "[" << index
                                                                    << "]");
            m_counterRows.push_back({now, a, index, packets, bytes});
        }
    }
    ScheduleNext(m_counterEvery, &P4SwitchSampler::ReadCounters);
}

void
P4SwitchSampler::ReadRegisters()
{
    P4SwitchCore* core = m_device->GetCore();
    NS_ABORT_MSG_IF(core == nullptr, "P4SwitchSampler: the switch has no P4 core to read");
    P4RuntimeApi api(*core);
    const int64_t now = Simulator::Now().GetNanoSeconds();
    for (uint32_t a = 0; a < m_registers.size(); a++)
    {
        const Array& reg = m_registers[a];
        for (uint64_t index = reg.first; index <= reg.last; index++)
        {
            bm::Data value;
            NS_ABORT_MSG_IF(api.RegisterRead(reg.name, index, &value) != 0,
                            "P4SwitchSampler: cannot read register " << reg.name << "[" << index
                                                                     << "]");
            std::ostringstream text;
            text << value;
            m_registerRows.push_back({now, a, index, text.str()});
        }
    }
    ScheduleNext(m_registerEvery, &P4SwitchSampler::ReadRegisters);
}

const std::vector<P4SwitchSampler::DepthRow>&
P4SwitchSampler::GetDepthRows() const
{
    return m_depthRows;
}

const std::vector<P4SwitchSampler::CounterRow>&
P4SwitchSampler::GetCounterRows() const
{
    return m_counterRows;
}

const std::vector<P4SwitchSampler::RegisterRow>&
P4SwitchSampler::GetRegisterRows() const
{
    return m_registerRows;
}

const std::vector<P4SwitchSampler::Array>&
P4SwitchSampler::GetCounters() const
{
    return m_counters;
}

const std::vector<P4SwitchSampler::Array>&
P4SwitchSampler::GetRegisters() const
{
    return m_registers;
}

} // namespace ns3
