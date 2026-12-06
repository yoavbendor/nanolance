// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#pragma once

// Per-PDU Lance row types for the --decode-l2l3 path. One flat, NANOM_DESCRIBE'd struct per PDU
// (Ethernet / VLAN / IPv4 / IPv6 / TCP / UDP): `packet_id` (the join key back to the L1 packet table)
// followed by the decoded header fields. The nanom bit fields (ubits<>) and endian wire scalars (be<>)
// from nm_protocols.hpp are decoded on access during the walk, so here they land as ordinary
// host-order integer columns; MAC / IP addresses stay as fixed-size byte arrays -> Arrow fixed-binary
// ("w:6"/"w:4"/"w:16"). soa<T> + soa_lance_writer turn each of these into a Lance table with no
// per-type writer code (see soa_lance_writer.hpp).

#include <nanowire/packet.hpp>

#include <array>
#include <cstdint>

#include <nanom/nanom.hpp>

namespace p2l_nanom {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

struct EthRow {
    u64 packet_id;
    std::array<u8, 6> dst, src;
    u16 ethertype;
};
struct VlanRow {
    u64 packet_id;
    u8 pcp, dei;
    u16 vid;
    u16 inner_ethertype;
};
struct Ipv4Row {
    u64 packet_id;
    u8 version, ihl, dscp, ecn;
    u16 total_length, identification;
    u8 flags;
    u16 frag_offset;
    u8 ttl, protocol;
    u16 checksum;
    std::array<u8, 4> src, dst;
};
struct Ipv6Row {
    u64 packet_id;
    u8 version, traffic_class;
    u32 flow_label;
    u16 payload_length;
    u8 next_header, hop_limit;
    std::array<u8, 16> src, dst;
};
struct TcpRow {
    u64 packet_id;
    u16 src_port, dst_port;
    u32 seq, ack;
    u8 data_offset, reserved;
    u16 flags;
    u16 window, checksum, urgent_ptr;
};
struct UdpRow {
    u64 packet_id;
    u16 src_port, dst_port, length, checksum;
};

// IPv6 extension-header rows (--decode-l2l3 over SRv6 / ext-header traffic). Schemas match the nanotins
// converter's ipv6_hopbyhop / ipv6_destopt / ipv6_routing / ipv6_srh_segment / ipv6_option tables.
struct Ipv6ExtOptRow {  // one shape for both Hop-by-Hop and Destination Options (routed to their tables)
    u64 packet_id;
    u8 next_header, hdr_ext_len;
};
struct Ipv6RoutingRow {  // Routing header / SRv6 SRH fixed part
    u64 packet_id;
    u8 next_header, hdr_ext_len, routing_type, segments_left, last_entry, flags;
    u16 tag;
};
struct Ipv6SrhSegmentRow {  // one row per SRv6 segment (address -> Arrow fixed_size_binary(16))
    u64 packet_id;
    u8 srh_order, segment_index;
    std::array<u8, 16> address;
};
struct Ipv6OptionRow {  // one row per IPv6/SRH TLV option
    u64 packet_id;
    u8 container_type, opt_type, opt_len;
};

struct Ipv4OptionRow {  // one row per IPv4 option (the nanotins ipv4_option table's columns)
    u64 packet_id;
    u8 opt_type, opt_len;
};

}  // namespace p2l_nanom

NANOM_DESCRIBE(p2l_nanom::EthRow, packet_id, dst, src, ethertype);
NANOM_DESCRIBE(p2l_nanom::VlanRow, packet_id, pcp, dei, vid, inner_ethertype);
NANOM_DESCRIBE(p2l_nanom::Ipv4Row, packet_id, version, ihl, dscp, ecn, total_length, identification, flags,
               frag_offset, ttl, protocol, checksum, src, dst);
NANOM_DESCRIBE(p2l_nanom::Ipv6Row, packet_id, version, traffic_class, flow_label, payload_length,
               next_header, hop_limit, src, dst);
NANOM_DESCRIBE(p2l_nanom::TcpRow, packet_id, src_port, dst_port, seq, ack, data_offset, reserved, flags,
               window, checksum, urgent_ptr);
NANOM_DESCRIBE(p2l_nanom::UdpRow, packet_id, src_port, dst_port, length, checksum);
NANOM_DESCRIBE(p2l_nanom::Ipv6ExtOptRow, packet_id, next_header, hdr_ext_len);
NANOM_DESCRIBE(p2l_nanom::Ipv6RoutingRow, packet_id, next_header, hdr_ext_len, routing_type, segments_left,
               last_entry, flags, tag);
NANOM_DESCRIBE(p2l_nanom::Ipv6SrhSegmentRow, packet_id, srh_order, segment_index, address);
NANOM_DESCRIBE(p2l_nanom::Ipv6OptionRow, packet_id, container_type, opt_type, opt_len);
NANOM_DESCRIBE(p2l_nanom::Ipv4OptionRow, packet_id, opt_type, opt_len);

namespace p2l_nanom {

// Converters: zero-copy nanowire header view -> flat Lance row for `packet_id`.
inline EthRow make_eth(u64 pid, const nanowire::ethernet_view& e) {
    return EthRow{pid, e.dst(), e.src(), e.ethertype()};
}
inline VlanRow make_vlan(u64 pid, const nanowire::vlan_view& v) {
    return VlanRow{pid, v.pcp(), u8(v.dei()), v.vid(), v.ethertype()};
}
inline Ipv4Row make_ipv4(u64 pid, const nanowire::ipv4_view& p) {
    const u8 flags = u8((u8(p.reserved()) << 2) | (u8(p.df()) << 1) | u8(p.mf()));
    return Ipv4Row{pid,
                   p.version(),
                   p.ihl(),
                   p.dscp(),
                   p.ecn(),
                   p.total_length(),
                   p.identification(),
                   flags,
                   p.frag_offset(),
                   p.ttl(),
                   p.protocol(),
                   p.checksum(),
                   p.src(),
                   p.dst()};
}
inline Ipv6Row make_ipv6(u64 pid, const nanowire::ipv6_view& p) {
    return Ipv6Row{pid,
                   p.version(),
                   p.traffic_class(),
                   p.flow_label(),
                   p.payload_length(),
                   p.next_header(),
                   p.hop_limit(),
                   p.src(),
                   p.dst()};
}
inline TcpRow make_tcp(u64 pid, const nanowire::tcp_view& t) {
    return TcpRow{pid,
                  t.src_port(),
                  t.dst_port(),
                  t.seq(),
                  t.ack(),
                  t.data_offset(),
                  nanowire::field<nanowire::wire::tcp_hdr, "reserved">(t.header().data()),
                  t.flags(),
                  t.window(),
                  t.checksum(),
                  t.urgent()};
}
inline UdpRow make_udp(u64 pid, const nanowire::udp_view& u) {
    return UdpRow{pid, u.src_port(), u.dst_port(), u.length(), u.checksum()};
}
inline Ipv6ExtOptRow make_ext_opt(u64 pid, const nanowire::ipv6_ext_view& e) {
    return Ipv6ExtOptRow{pid, e.next_header(), u8(e.header()[1])};
}
inline Ipv6RoutingRow make_ipv6_routing(u64 pid, const nanowire::ipv6_ext_view& e,
                                        const nanowire::ipv6_routing_view& r) {
    return Ipv6RoutingRow{pid,
                          r.next_header(),
                          u8(e.header()[1]),
                          r.routing_type(),
                          r.segments_left(),
                          r.last_entry(),
                          r.flags(),
                          r.tag()};
}

}  // namespace p2l_nanom
