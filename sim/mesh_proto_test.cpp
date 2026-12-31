/*
 * Unit tests for apps/app_mesh/mesh/mesh_proto.cpp: node names must survive
 * the trip from a protobuf to a mesh_event_t, by every route they arrive.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "mesh_proto.h"
#include "pb_decode.h"
#include "pb_encode.h"
#include "meshtastic/mesh.pb.h"

static int fails = 0;
#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            fails++;                                                        \
        }                                                                   \
    } while (0)

static const uint32_t NODE = 0x365ef8e1;

static size_t encode(const meshtastic_FromRadio *fr, uint8_t *buf, size_t cap)
{
    pb_ostream_t os = pb_ostream_from_buffer(buf, cap);
    return pb_encode(&os, meshtastic_FromRadio_fields, fr) ? os.bytes_written : 0;
}

static void check_named(const mesh_event_t &ev)
{
    CHECK(ev.kind == MESH_EV_NODE_INFO);
    CHECK(ev.u.node.num == NODE && ev.u.node.has_user);
    CHECK(strcmp(ev.u.node.long_name, "Rooftop Relay") == 0);
    CHECK(strcmp(ev.u.node.short_name, "ROOF") == 0);
}

/* Bluetooth, first sync: the radio replays its node database. */
static void test_sync_node_info(void)
{
    meshtastic_FromRadio fr  = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant = meshtastic_FromRadio_node_info_tag;
    fr.node_info.num         = NODE;
    fr.node_info.has_user    = true;
    strcpy(fr.node_info.user.long_name, "Rooftop Relay");
    strcpy(fr.node_info.user.short_name, "ROOF");
    uint8_t      buf[512];
    size_t       n = encode(&fr, buf, sizeof(buf));
    mesh_event_t ev;
    CHECK(n && mesh_decode_fromradio(buf, (uint16_t)n, &ev));
    check_named(ev);
}

/* Bluetooth, after the sync: a node announces itself and the radio forwards
 * the packet. hop_start 0 means the sender did not say. */
static void test_live_node_info(uint8_t hop_start, uint8_t hop_limit, bool hops_valid, int hops)
{
    uint8_t data[256];
    size_t  dn = mesh_encode_data_user(NODE, "Rooftop Relay", "ROOF", false, data, sizeof(data));
    CHECK(dn);
    meshtastic_FromRadio fr         = meshtastic_FromRadio_init_zero;
    fr.which_payload_variant        = meshtastic_FromRadio_packet_tag;
    fr.packet.from                  = NODE;
    fr.packet.rx_snr                = -7.5f;
    fr.packet.hop_start             = hop_start;
    fr.packet.hop_limit             = hop_limit;
    fr.packet.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    pb_istream_t is = pb_istream_from_buffer(data, dn);
    CHECK(pb_decode(&is, meshtastic_Data_fields, &fr.packet.decoded));

    uint8_t      buf[512];
    size_t       n = encode(&fr, buf, sizeof(buf));
    mesh_event_t ev;
    CHECK(n && mesh_decode_fromradio(buf, (uint16_t)n, &ev));
    check_named(ev);
    CHECK(fabsf(ev.u.node.snr + 7.5f) < 0.01f);
    CHECK(ev.u.node.hops_valid == hops_valid && ev.u.node.hops == hops);
}

/* Built-in LoRa: the same announcement straight off the air. */
static void test_ota_node_info(void)
{
    uint8_t      data[256];
    size_t       n = mesh_encode_data_user(NODE, "Rooftop Relay", "ROOF", false, data, sizeof(data));
    mesh_event_t ev;
    int          port = 0;
    CHECK(n && mesh_decode_data(data, n, NODE, &ev, &port));
    CHECK(port == meshtastic_PortNum_NODEINFO_APP);
    check_named(ev);
}

/* Firmware 2.8 signs its broadcasts: a 64-byte field our Data does not know. */
static void test_ota_signed_node_info(void)
{
    uint8_t      data[256];
    size_t       n = mesh_encode_data_user(NODE, "Rooftop Relay", "ROOF", false, data, sizeof(data));
    mesh_event_t ev;
    CHECK(n && n + 66 <= sizeof(data));
    data[n++] = (10 << 3) | 2; /* field 10, length-delimited */
    data[n++] = 64;
    memset(data + n, 0xA5, 64);
    n += 64;
    CHECK(mesh_decode_data(data, n, NODE, &ev, NULL));
    check_named(ev);
}

static void test_default_names(void)
{
    char l[40], s[8];
    mesh_default_names(NODE, l, sizeof(l), s, sizeof(s));
    CHECK(strcmp(l, "Meshtastic f8e1") == 0 && strcmp(s, "f8e1") == 0);
    mesh_default_names(0x12340007, l, sizeof(l), s, sizeof(s));
    CHECK(strcmp(l, "Meshtastic 0007") == 0 && strcmp(s, "0007") == 0);
}

int main(void)
{
    test_sync_node_info();
    test_live_node_info(7, 5, true, 2);
    test_live_node_info(3, 3, true, 0);
    test_live_node_info(0, 3, false, 0);
    test_ota_node_info();
    test_ota_signed_node_info();
    test_default_names();
    if (fails) {
        fprintf(stderr, "%d check(s) failed\n", fails);
        return 1;
    }
    printf("mesh_proto_test: all passed\n");
    return 0;
}
