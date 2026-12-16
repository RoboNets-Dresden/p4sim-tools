/*
 * Copyright (c) 2026 TU Dresden
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
 */

/*
 * ipv4-router.p4: the reference program of the routing of p4sim-tools
 * (doc/scenario.md, keys topology and routing). It forwards IPv4 packets by
 * the longest prefix of their destination, to one next hop or to a group of
 * equal-cost next hops (ECMP). A group picks its member by a hash of the
 * addresses, the protocol and the ports, so the packets of a flow take one
 * path. It rewrites the MAC addresses, decrements the TTL and keeps the rest
 * of the packet, the IPv4 identification included. Other packets are dropped:
 * the hosts of a scenario know the MAC addresses of their gateways
 * (static_arp). With a threshold (key ecn), it marks an ECN-capable packet
 * with CE when the queue of its port holds that many packets or more as the
 * packet enters it. Counter port_tx counts the packets that leave each port
 * and their bytes as they entered the switch (index: the port), for
 * output.counters.
 *
 * The runner fills its tables:
 *   table_add ipv4_lpm forward <prefix> => <source MAC> <destination MAC> <port>
 *   table_add ipv4_lpm ecmp_select <prefix> => <group> <members>
 *   table_add ecmp_nhop forward <group> <member> => <source MAC> <destination MAC> <port>
 *   table_set_default ecn_threshold set_ecn_threshold <packets>
 *
 * Compiled with p4c-bm2-ss --arch v1model -o ipv4-router.json ipv4-router.p4
 */

#include <core.p4>
#include <v1model.p4>

const bit<16> TYPE_IPV4 = 0x0800;
const bit<8> PROTO_TCP = 6;
const bit<8> PROTO_UDP = 17;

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

/// The first four bytes of UDP and TCP headers
header ports_h {
    bit<16> srcPort;
    bit<16> dstPort;
}

struct headers_t {
    ethernet_h ethernet;
    ipv4_h ipv4;
    ports_h ports;
}

struct metadata_t {
    bit<16> srcPort;    // the ports of UDP and TCP packets, else 0
    bit<16> dstPort;
    bit<16> ecmpGroup;  // the group that ipv4_lpm picked
    bit<16> ecmpMember; // the member of the group, by the hash of the flow
    bit<19> ecnThreshold; // mark ECN from this depth of the queue on; 0 for never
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
            (5, 0, PROTO_UDP): parse_ports;
            (5, 0, PROTO_TCP): parse_ports;
            default: accept;
        }
    }

    state parse_ports {
        packet.extract(hdr.ports);
        meta.srcPort = hdr.ports.srcPort;
        meta.dstPort = hdr.ports.dstPort;
        transition accept;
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

    apply {
        port_tx.count((bit<32>) standard_metadata.egress_port);
        ecn_threshold.apply();
        // ECT(0) or ECT(1) becomes CE (RFC 3168)
        if (hdr.ipv4.isValid() && meta.ecnThreshold != 0 &&
            (hdr.ipv4.ecn == 1 || hdr.ipv4.ecn == 2) &&
            standard_metadata.enq_qdepth >= meta.ecnThreshold) {
            hdr.ipv4.ecn = 3;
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
    }
}

control RouterDeparser(packet_out packet, in headers_t hdr) {
    apply {
        packet.emit(hdr.ethernet);
        packet.emit(hdr.ipv4);
        packet.emit(hdr.ports);
    }
}

V1Switch(RouterParser(),
         RouterVerifyChecksum(),
         RouterIngress(),
         RouterEgress(),
         RouterComputeChecksum(),
         RouterDeparser()) main;
