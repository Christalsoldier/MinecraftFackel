#include <stdio.h>
#include <string.h>
#include <errno.h>
#include "esp_log.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "minecraft_query.h"
#include "wifi_config.h"

#define TAG "minecraft_query"

#define HANDSHAKE_PAYLOAD_MAX 256
#define HANDSHAKE_PACKET_MAX  270
#define RECV_BUFFER_MAX       25000
#define JSON_BUFFER_MAX       768

// Keep large query buffers out of task stack to avoid stack canary faults.
static uint8_t s_handshake_payload[HANDSHAKE_PAYLOAD_MAX];
static uint8_t s_handshake_packet[HANDSHAKE_PACKET_MAX];
static uint8_t s_recv_buf[RECV_BUFFER_MAX];
static char s_json[JSON_BUFFER_MAX];

static int encode_varint(uint8_t *dst, int value)
{
    int i = 0;
    do {
        uint8_t temp = (uint8_t)(value & 0x7F);
        value >>= 7;
        if (value != 0) {
            temp |= 0x80;
        }
        dst[i++] = temp;
    } while (value != 0 && i < 5);
    return i;
}

static int decode_varint_from_buffer(const uint8_t *src, int src_len, int *value_out)
{
    int value = 0;
    int position = 0;
    int i = 0;

    while (i < src_len && i < 5) {
        uint8_t current = src[i++];
        value |= (int)(current & 0x7F) << position;
        if ((current & 0x80) == 0) {
            *value_out = value;
            return i;
        }
        position += 7;
    }

    return -1;
}

static int recv_status_packet(int sock, uint8_t *buf, int buf_size)
{
    int total = 0;
    int expected_total = -1;

    while (total < buf_size) {
        int r = recv(sock, &buf[total], buf_size - total, 0);
        if (r <= 0) {
            break;
        }

        total += r;

        if (expected_total < 0) {
            int packet_len = 0;
            int packet_len_size = decode_varint_from_buffer(buf, total, &packet_len);
            if (packet_len_size > 0) {
                expected_total = packet_len_size + packet_len;
                if (expected_total > buf_size) {
                    ESP_LOGE(TAG, "Status packet too large: need %d bytes, have %d", expected_total, buf_size);
                    return -1;
                }
            }
        }

        if (expected_total > 0 && total >= expected_total) {
            return expected_total;
        }
    }

    if (expected_total > 0 && total < expected_total) {
        ESP_LOGE(TAG, "Incomplete status packet: got %d/%d bytes", total, expected_total);
    }

    return total;
}

bool query_minecraft_server(void)
{
    struct sockaddr_in dest_addr;
    dest_addr.sin_addr.s_addr = inet_addr(config.mc_server_ip);
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_port = htons(config.mc_server_port);

    int sock = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "Unable to create socket: errno %d", errno);
        return false;
    }

    if (connect(sock, (struct sockaddr *)&dest_addr, sizeof(dest_addr)) != 0) {
        ESP_LOGE(TAG, "Socket unable to connect: errno %d", errno);
        close(sock);
        return false;
    }

    struct timeval timeout = {
        .tv_sec = 3,
        .tv_usec = 0,
    };
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    // Handshake packet payload:
    // [packet_id=0x00][protocol_version varint][-host-][port][next_state=1]
    int payload_len = 0;
    s_handshake_payload[payload_len++] = 0x00;
    payload_len += encode_varint(&s_handshake_payload[payload_len], 765); // Modern Java protocol version

    int host_len = (int)strlen(config.mc_server_ip);
    payload_len += encode_varint(&s_handshake_payload[payload_len], host_len);
    memcpy(&s_handshake_payload[payload_len], config.mc_server_ip, (size_t)host_len);
    payload_len += host_len;

    s_handshake_payload[payload_len++] = (uint8_t)((config.mc_server_port >> 8) & 0xFF);
    s_handshake_payload[payload_len++] = (uint8_t)(config.mc_server_port & 0xFF);
    s_handshake_payload[payload_len++] = 0x01; // status state

    int handshake_len_len = encode_varint(s_handshake_packet, payload_len);
    memcpy(&s_handshake_packet[handshake_len_len], s_handshake_payload, (size_t)payload_len);
    int handshake_total_len = handshake_len_len + payload_len;

    if (send(sock, s_handshake_packet, handshake_total_len, 0) != handshake_total_len) {
        ESP_LOGE(TAG, "Failed to send handshake");
        close(sock);
        return false;
    }

    // Status request packet: [length=1][packet_id=0x00]
    const uint8_t status_request[] = {0x01, 0x00};
    if (send(sock, status_request, sizeof(status_request), 0) != (int)sizeof(status_request)) {
        ESP_LOGE(TAG, "Failed to send status request");
        close(sock);
        return false;
    }

    // Receive full response packet (TCP may split payload across multiple frames)
    int recv_len = recv_status_packet(sock, s_recv_buf, sizeof(s_recv_buf));
    close(sock);

    if (recv_len <= 0) {
        ESP_LOGE(TAG, "Failed to receive data");
        return false;
    }

    int packet_len = 0;
    int packet_len_size = decode_varint_from_buffer(s_recv_buf, recv_len, &packet_len);
    if (packet_len_size < 0 || packet_len_size >= recv_len) {
        ESP_LOGE(TAG, "Invalid status response packet length");
        return false;
    }

    int packet_id = 0;
    int packet_id_size = decode_varint_from_buffer(
        &s_recv_buf[packet_len_size],
        recv_len - packet_len_size,
        &packet_id
    );
    if (packet_id_size < 0 || packet_id != 0x00) {
        ESP_LOGE(TAG, "Invalid status response packet id");
        return false;
    }

    int json_len = 0;
    int json_len_size = decode_varint_from_buffer(
        &s_recv_buf[packet_len_size + packet_id_size],
        recv_len - (packet_len_size + packet_id_size),
        &json_len
    );
    if (json_len_size < 0 || json_len <= 0) {
        ESP_LOGE(TAG, "Invalid JSON length in status response");
        return false;
    }

    int json_offset = packet_len_size + packet_id_size + json_len_size;
    if (json_offset + json_len > recv_len) {
        ESP_LOGE(TAG, "Status JSON truncated");
        return false;
    }

    int copy_len = json_len;
    if (copy_len >= (int)sizeof(s_json)) {
        copy_len = (int)sizeof(s_json) - 1;
    }
    memcpy(s_json, &s_recv_buf[json_offset], (size_t)copy_len);
    s_json[copy_len] = '\0';

    char *online_ptr = strstr(s_json, "\"online\"");
    if (!online_ptr) {
        ESP_LOGE(TAG, "No online field in JSON response");
        return false;
    }

    int online = 0;
    if (sscanf(online_ptr, "\"online\":%d", &online) != 1) {
        // Allow optional spaces after colon.
        if (sscanf(online_ptr, "\"online\" : %d", &online) != 1) {
            ESP_LOGE(TAG, "Failed to parse online player count");
            return false;
        }
    }

    ESP_LOGI(TAG, "Java server %s:%d online players: %d", config.mc_server_ip, config.mc_server_port, online);
    return online > 0;
}