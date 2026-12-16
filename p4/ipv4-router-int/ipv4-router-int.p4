/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

/*
 * ipv4-router-int.p4: the program of routing with key int (doc/scenario.md):
 * ipv4-router.p4 with in-band network telemetry, INT-MD ("eMbed data") over
 * UDP, with the headers of the INT dataplane specification 2.1. The INT part
 * follows P4sim's examples/p4src/int/int.p4. The routes, ECMP, ECN marking and
 * counter port_tx are those of ipv4-router.p4.
 *
 * - Source (table int_watchlist): a UDP packet of a watched flow, by the port
 *   it came in on, its addresses and its UDP destination port, gets the INT
 *   headers behind its UDP header: the 4-byte shim and the 12-byte INT-MD
 *   header, which asks each hop for the instructions 0xF000: switch ID,
 *   ingress and egress port, hop latency, queue ID and queue occupancy, 16
 *   bytes per hop. Its DSCP becomes INT_DSCP; the shim keeps the original.
 * - Each switch on the way, the source included, puts its metadata in front of
 *   the stack and counts down Remaining Hop Count; at 0 it adds nothing and
 *   sets the E bit. The hop latency is the time from the ingress to the egress
 *   of the switch in nanoseconds, its PipelineDelay and the wait in the queue;
 *   the queue occupancy is the packets that stayed in the queue (deq_qdepth).
 * - Sink (table int_sink_ports): at a port to a host, the packet loses the INT
 *   headers and gets its DSCP back, so that the host receives it as it was
 *   sent. An ingress clone of it becomes the report: the packet as it reached
 *   the sink, with the sink's metadata, cut after the stack, in a UDP datagram
 *   to the collector (table int_report), through the port of mirroring session
 *   1. The clone leaves through that port, so the sink's hop latency and queue
 *   are those of the port to the collector, not of the port to the host.
 *   A switch that is source and sink of a packet reports one hop.
 *
 * The program reads only the INT headers that its own source writes. The hosts
 * send UDP without a checksum (ns-3's default); with one, each hop would have
 * to update it. Packets with IPv4 options get no INT.
 *
 * The runner fills its tables, those of ipv4-router.p4 and:
 *   table_set_default int_switch_id set_switch_id <switch number, from 1>
 *   table_add int_watchlist int_source <port> <source> <destination> <UDP port> => <hops>
 *   table_add int_sink_ports int_sink <port of a host> => 1
 *   mirroring_add 1 <port towards the collector>
 *   table_set_default int_report send_int_report <source MAC> <destination MAC>
 *       <source address> <collector address> <UDP port>
 *
 * Compiled with p4c-bm2-ss --arch v1model -o ipv4-router-int.json ipv4-router-int.p4
 */

#include <core.p4>
#include <v1model.p4>

#define MAX_HOPS 8

const bit<16> TYPE_IPV4 = 0x0800;
const bit<8> PROTO_TCP = 6;
const bit<8> PROTO_UDP = 17;
const bit<6> INT_DSCP = 0x17;             // marks INT; the operator chooses the value
const bit<16> INT_INSTRUCTIONS = 0xF000;
const bit<5> INT_HOP_WORDS = 4;           // 16 bytes of metadata per hop
const bit<32> INSTANCE_NORMAL = 0;
const bit<32> INSTANCE_INGRESS_CLONE = 1;

typedef bit<48> mac_t;
typedef bit<32> ipv4_t;
typedef bit<9> port_t;

header ethernet_h {
    mac_t dstAddr;
    mac_t srcAddr;
    bit<16> etherType;
}

header ipv4_h {
    bit<4> version;
    bit<4> ihl;
    bit<6> dscp;
    bit<2> ecn;
    bit<16> totalLen;
    bit<16> identification;
    bit<3> flags;
    bit<13> fragOffset;
    bit<8> ttl;
    bit<8> protocol;
    bit<16> hdrChecksum;
    ipv4_t srcAddr;
    ipv4_t dstAddr;
}

header udp_h {
    bit<16> srcPort;
    bit<16> dstPort;
    bit<16> length_;
    bit<16> checksum;
}

/// The first four bytes of a TCP header
header ports_h {
    bit<16> srcPort;
    bit<16> dstPort;
}

/// INT shim header for UDP
header int_shim_h {
    bit<4> type;     // 1: INT-MD
    bit<2> npt;      // 0: INT marked by the DSCP
    bit<2> rsvd;
    bit<8> len;      // the INT-MD header and the stack, in 4-byte words
    bit<8> rsvd2;
    bit<6> dscp;     // the original DSCP
    bit<2> rsvd3;
}

/// INT-MD metadata header
header int_md_h {
    bit<4> ver;      // 2
    bit<1> d;        // the sink drops the packet
    bit<1> e;        // a hop found Remaining Hop Count at 0
    bit<1> m;        // a hop found the MTU too small
    bit<12> rsvd;
    bit<5> hopMl;    // words of metadata per hop
    bit<8> remainingHopCnt;
    bit<16> instructions;
    bit<16> domainId;
    bit<16> dsInstructions;
    bit<16> dsFlags;
}

/// The metadata of one hop for the instructions 0xF000
header int_hop_h {
    bit<32> switchId;
    bit<16> ingressPort;
    bit<16> egressPort;
    bit<32> hopLatency;
    bit<8> queueId;
    bit<24> queueOccupancy;
}

struct headers_t {
    ethernet_h reportEthernet;
    ipv4_h reportIpv4;
    udp_h reportUdp;
    ethernet_h ethernet;
    ipv4_h ipv4;
    udp_h udp;
    ports_h tcp;
    int_shim_h intShim;
    int_md_h intMd;
    int_hop_h intHop;              // this switch's metadata
    int_hop_h[MAX_HOPS] intStack;  // the metadata of the switches before
}

struct metadata_t {
    bit<16> srcPort;      // the ports of UDP and TCP packets, else 0
    bit<16> dstPort;
    bit<16> ecmpGroup;    // the group that ipv4_lpm picked
    bit<16> ecmpMember;   // the member of the group, by the hash of the flow
    bit<19> ecnThreshold; // mark ECN from this depth of the queue on; 0 for never
    bit<8> intWords;      // parser: words of the stack still to read
    bit<1> intSink;
    bit<32> switchId;
    // The report clone keeps these (field list 1)
    @field_list(1)
    bit<1> intSource;
    @field_list(1)
    bit<8> intMaxHops;
    @field_list(1)
    bit<9> ingressPort;
    @field_list(1)
    bit<9> egressPort;
    @field_list(1)
    bit<48> ingressTimestamp;
}

parser RouterParser(packet_in packet,
                    out headers_t hdr,
                    inout metadata_t meta,
                    inout standard_metadata_t standard_metadata) {
    state start {
        packet.extract(hdr.ethernet);
        transition select(hdr.ethernet.etherType) {
            TYPE_IPV4: parse_ipv4;
            default: accept;
        }
    }

    state parse_ipv4 {
        packet.extract(hdr.ipv4);
        // The ports of the first fragment of a packet without IPv4 options
        transition select(hdr.ipv4.ihl, hdr.ipv4.fragOffset, hdr.ipv4.protocol) {
            (5, 0, PROTO_UDP): parse_udp;
            (5, 0, PROTO_TCP): parse_tcp;
            default: accept;
        }
    }

    state parse_tcp {
        packet.extract(hdr.tcp);
        meta.srcPort = hdr.tcp.srcPort;
        meta.dstPort = hdr.tcp.dstPort;
        transition accept;
    }

    state parse_udp {
        packet.extract(hdr.udp);
        meta.srcPort = hdr.udp.srcPort;
        meta.dstPort = hdr.udp.dstPort;
        transition select(hdr.ipv4.dscp) {
            INT_DSCP: parse_int;
            default: accept;
        }
    }

    state parse_int {
        packet.extract(hdr.intShim);
        packet.extract(hdr.intMd);
        meta.intWords = hdr.intShim.len - 3; // the stack
        transition select(meta.intWords) {
            0: accept;
            default: parse_int_hop;
        }
    }

    state parse_int_hop {
        packet.extract(hdr.intStack.next);
        meta.intWords = meta.intWords - (bit<8>) INT_HOP_WORDS;
        transition select(meta.intWords) {
            0: accept;
            default: parse_int_hop;
        }
    }
}

control RouterVerifyChecksum(inout headers_t hdr, inout metadata_t meta) {
    // ns-3 leaves IPv4 checksums out unless they are enabled: no check here
    apply { }
}

control RouterIngress(inout headers_t hdr,
                      inout metadata_t meta,
                      inout standard_metadata_t standard_metadata) {
    action drop() {
        mark_to_drop(standard_metadata);
    }

    action forward(mac_t srcAddr, mac_t dstAddr, port_t port) {
        hdr.ethernet.srcAddr = srcAddr;
        hdr.ethernet.dstAddr = dstAddr;
        standard_metadata.egress_spec = port;
    }

    action ecmp_select(bit<16> group, bit<16> members) {
        meta.ecmpGroup = group;
        hash(meta.ecmpMember,
             HashAlgorithm.crc16,
             (bit<16>)0,
             { hdr.ipv4.srcAddr, hdr.ipv4.dstAddr, hdr.ipv4.protocol, meta.srcPort, meta.dstPort },
             members);
    }

    table ipv4_lpm {
        key = {
            hdr.ipv4.dstAddr: lpm;
        }
        actions = {
            forward;
            ecmp_select;
            drop;
        }
        size = 65536;
        default_action = drop();
    }

    table ecmp_nhop {
        key = {
            meta.ecmpGroup: exact;
            meta.ecmpMember: exact;
        }
        actions = {
            forward;
            drop;
        }
        size = 65536;
        default_action = drop();
    }

    // INT source: the flows to watch, by the port of their sender
    action int_source(bit<8> maxHops) {
        meta.intSource = 1;
        meta.intMaxHops = maxHops;
    }

    table int_watchlist {
        key = {
            standard_metadata.ingress_port: exact;
            hdr.ipv4.srcAddr: exact;
            hdr.ipv4.dstAddr: exact;
            hdr.udp.dstPort: exact;
        }
        actions = {
            int_source;
            NoAction;
        }
        size = 4096;
        default_action = NoAction();
    }

    // INT sink: the ports to hosts. The egress removes the INT headers; the
    // clone, for the mirroring session of the collector, becomes the report
    action int_sink(bit<32> reportSession) {
        meta.intSink = 1;
        clone_preserving_field_list(CloneType.I2E, reportSession, 1);
    }

    table int_sink_ports {
        key = {
            standard_metadata.egress_spec: exact;
        }
        actions = {
            int_sink;
            NoAction;
        }
        size = 512;
        default_action = NoAction();
    }

    apply {
        if (!hdr.ipv4.isValid() || hdr.ipv4.ttl <= 1) {
            drop();
        } else {
            hdr.ipv4.ttl = hdr.ipv4.ttl - 1;
            switch (ipv4_lpm.apply().action_run) {
                ecmp_select: {
                    ecmp_nhop.apply();
                }
            }
            meta.ingressPort = standard_metadata.ingress_port;
            meta.egressPort = standard_metadata.egress_spec;
            meta.ingressTimestamp = standard_metadata.ingress_global_timestamp;
            if (hdr.udp.isValid() && !hdr.intShim.isValid()) {
                int_watchlist.apply();
            }
            if (hdr.intShim.isValid() || meta.intSource == 1) {
                int_sink_ports.apply();
            }
        }
    }
}

control RouterEgress(inout headers_t hdr,
                     inout metadata_t meta,
                     inout standard_metadata_t standard_metadata) {
    // The packets that leave each port, and their bytes
    counter(512, CounterType.packets_and_bytes) port_tx;

    action set_ecn_threshold(bit<19> threshold) {
        meta.ecnThreshold = threshold;
    }

    table ecn_threshold {
        actions = {
            set_ecn_threshold;
            NoAction;
        }
        default_action = NoAction();
    }

    action set_switch_id(bit<32> switchId) {
        meta.switchId = switchId;
    }

    table int_switch_id {
        actions = {
            set_switch_id;
        }
        default_action = set_switch_id(0);
    }

    // The source: the shim and the INT-MD header, with an empty stack
    action add_int_headers() {
        hdr.intShim.setValid();
        hdr.intShim.type = 1;
        hdr.intShim.npt = 0;
        hdr.intShim.rsvd = 0;
        hdr.intShim.len = 3;
        hdr.intShim.rsvd2 = 0;
        hdr.intShim.dscp = hdr.ipv4.dscp;
        hdr.intShim.rsvd3 = 0;
        hdr.intMd.setValid();
        hdr.intMd.ver = 2;
        hdr.intMd.d = 0;
        hdr.intMd.e = 0;
        hdr.intMd.m = 0;
        hdr.intMd.rsvd = 0;
        hdr.intMd.hopMl = INT_HOP_WORDS;
        hdr.intMd.remainingHopCnt = meta.intMaxHops;
        hdr.intMd.instructions = INT_INSTRUCTIONS;
        hdr.intMd.domainId = 0;
        hdr.intMd.dsInstructions = 0;
        hdr.intMd.dsFlags = 0;
        hdr.ipv4.dscp = INT_DSCP;
        hdr.ipv4.totalLen = hdr.ipv4.totalLen + 16;
        hdr.udp.length_ = hdr.udp.length_ + 16;
    }

    // Each hop: its metadata in front of the stack
    action add_int_hop() {
        hdr.intHop.setValid();
        hdr.intHop.switchId = meta.switchId;
        hdr.intHop.ingressPort = (bit<16>) meta.ingressPort;
        hdr.intHop.egressPort = (bit<16>) meta.egressPort;
        hdr.intHop.hopLatency =
            (bit<32>) (standard_metadata.egress_global_timestamp - meta.ingressTimestamp);
        // v1model.p4 has no qid; with strict priority the queue is the priority
        hdr.intHop.queueId = (bit<8>) standard_metadata.priority;
        hdr.intHop.queueOccupancy = (bit<24>) standard_metadata.deq_qdepth;
        hdr.intMd.remainingHopCnt = hdr.intMd.remainingHopCnt - 1;
        hdr.intShim.len = hdr.intShim.len + (bit<8>) INT_HOP_WORDS;
        hdr.ipv4.totalLen = hdr.ipv4.totalLen + 16;
        hdr.udp.length_ = hdr.udp.length_ + 16;
    }

    // The sink: the packet as its sender sent it
    action remove_int_headers() {
        bit<16> intBytes = ((bit<16>) hdr.intShim.len + 1) << 2; // with the shim
        hdr.ipv4.dscp = hdr.intShim.dscp;
        hdr.ipv4.totalLen = hdr.ipv4.totalLen - intBytes;
        hdr.udp.length_ = hdr.udp.length_ - intBytes;
        hdr.intShim.setInvalid();
        hdr.intMd.setInvalid();
        hdr.intStack.pop_front(MAX_HOPS);
    }

    // The report: the clone up to the end of the stack, in a UDP datagram
    action send_int_report(mac_t srcMac, mac_t dstMac, ipv4_t srcAddr, ipv4_t dstAddr,
                           bit<16> dstPort) {
        // Ethernet, IPv4, UDP, shim, INT-MD header and stack of the clone
        bit<16> inner = 14 + 20 + 8 + 4 + ((bit<16>) hdr.intShim.len << 2);
        hdr.reportEthernet.setValid();
        hdr.reportEthernet.dstAddr = dstMac;
        hdr.reportEthernet.srcAddr = srcMac;
        hdr.reportEthernet.etherType = TYPE_IPV4;
        hdr.reportIpv4.setValid();
        hdr.reportIpv4.version = 4;
        hdr.reportIpv4.ihl = 5;
        hdr.reportIpv4.dscp = 0;
        hdr.reportIpv4.ecn = 0;
        hdr.reportIpv4.totalLen = 20 + 8 + inner;
        hdr.reportIpv4.identification = 0;
        hdr.reportIpv4.flags = 0;
        hdr.reportIpv4.fragOffset = 0;
        hdr.reportIpv4.ttl = 64;
        hdr.reportIpv4.protocol = PROTO_UDP;
        hdr.reportIpv4.hdrChecksum = 0;
        hdr.reportIpv4.srcAddr = srcAddr;
        hdr.reportIpv4.dstAddr = dstAddr;
        hdr.reportUdp.setValid();
        hdr.reportUdp.srcPort = dstPort;
        hdr.reportUdp.dstPort = dstPort;
        hdr.reportUdp.length_ = 8 + inner;
        hdr.reportUdp.checksum = 0;
        truncate((bit<32>) (14 + 20 + 8 + inner));
    }

    table int_report {
        actions = {
            send_int_report;
            NoAction;
        }
        default_action = NoAction();
    }

    apply {
        port_tx.count((bit<32>) standard_metadata.egress_port);
        if (standard_metadata.instance_type == INSTANCE_NORMAL) {
            ecn_threshold.apply();
            // ECT(0) or ECT(1) becomes CE (RFC 3168)
            if (hdr.ipv4.isValid() && meta.ecnThreshold != 0 &&
                (hdr.ipv4.ecn == 1 || hdr.ipv4.ecn == 2) &&
                standard_metadata.enq_qdepth >= meta.ecnThreshold) {
                hdr.ipv4.ecn = 3;
            }
        }
        if (standard_metadata.instance_type == INSTANCE_NORMAL && meta.intSink == 1) {
            // A source that is the sink too has added nothing
            if (hdr.intShim.isValid()) {
                remove_int_headers();
            }
        } else if (hdr.ipv4.isValid()) {
            int_switch_id.apply();
            if (meta.intSource == 1 && !hdr.intShim.isValid()) {
                add_int_headers();
            }
            if (hdr.intMd.isValid() && hdr.intMd.instructions == INT_INSTRUCTIONS &&
                hdr.intMd.hopMl == INT_HOP_WORDS) {
                if (hdr.intMd.remainingHopCnt == 0) {
                    hdr.intMd.e = 1;
                } else {
                    add_int_hop();
                }
            }
            if (standard_metadata.instance_type == INSTANCE_INGRESS_CLONE) {
                if (hdr.intShim.isValid()) {
                    int_report.apply();
                } else {
                    mark_to_drop(standard_metadata);
                }
            }
        }
    }
}

control RouterComputeChecksum(inout headers_t hdr, inout metadata_t meta) {
    apply {
        update_checksum(
            hdr.ipv4.isValid(),
            { hdr.ipv4.version,
              hdr.ipv4.ihl,
              hdr.ipv4.dscp,
              hdr.ipv4.ecn,
              hdr.ipv4.totalLen,
              hdr.ipv4.identification,
              hdr.ipv4.flags,
              hdr.ipv4.fragOffset,
              hdr.ipv4.ttl,
              hdr.ipv4.protocol,
              hdr.ipv4.srcAddr,
              hdr.ipv4.dstAddr },
            hdr.ipv4.hdrChecksum,
            HashAlgorithm.csum16);
        update_checksum(
            hdr.reportIpv4.isValid(),
            { hdr.reportIpv4.version,
              hdr.reportIpv4.ihl,
              hdr.reportIpv4.dscp,
              hdr.reportIpv4.ecn,
              hdr.reportIpv4.totalLen,
              hdr.reportIpv4.identification,
              hdr.reportIpv4.flags,
              hdr.reportIpv4.fragOffset,
              hdr.reportIpv4.ttl,
              hdr.reportIpv4.protocol,
              hdr.reportIpv4.srcAddr,
              hdr.reportIpv4.dstAddr },
            hdr.reportIpv4.hdrChecksum,
            HashAlgorithm.csum16);
    }
}

control RouterDeparser(packet_out packet, in headers_t hdr) {
    apply {
        packet.emit(hdr.reportEthernet);
        packet.emit(hdr.reportIpv4);
        packet.emit(hdr.reportUdp);
        packet.emit(hdr.ethernet);
        packet.emit(hdr.ipv4);
        packet.emit(hdr.udp);
        packet.emit(hdr.tcp);
        packet.emit(hdr.intShim);
        packet.emit(hdr.intMd);
        packet.emit(hdr.intHop);
        packet.emit(hdr.intStack);
    }
}

V1Switch(RouterParser(),
         RouterVerifyChecksum(),
         RouterIngress(),
         RouterEgress(),
         RouterComputeChecksum(),
         RouterDeparser()) main;
