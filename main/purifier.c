#include "purifier.h"
#include "philips_protocol.h"
#include "widgets.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "lwip/etharp.h"
#include "lwip/tcpip.h"
#include "mbedtls/aes.h"
#include "mbedtls/md5.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

enum { PACKET = 8192, READ = -1 };
typedef struct {
    char ip[16], model[32];
    int power, pm;
    const char *message;
} device_t;
static lv_obj_t *panel, *address, *keyboard, *status, *power, *find, *connect_btn, *selector[2], *auth;
static bool mi, editing_key;
static char mi_token[33];
static device_t saved[2];
static QueueHandle_t replies;
static portMUX_TYPE ip_lock = portMUX_INITIALIZER_UNLOCKED;
static char pending_ip[2][16];
static TaskHandle_t discovery;
static device_t current, request;
static bool busy;
static bool auto_find;
static char philips_ip[16];

static void hex(char *dst, const unsigned char *src, size_t n)
{
    const char *digits = "0123456789ABCDEF";
    for (size_t i = 0; i < n; i++) {
        dst[2*i] = digits[src[i] >> 4];
        dst[2*i+1] = digits[src[i] & 15];
    }
}

static bool digest(const char *data, size_t n, char *out)
{
    unsigned char hash[32];
    if (mbedtls_sha256((const unsigned char *)data, n, hash, 0)) return false;
    hex(out, hash, sizeof(hash));
    return true;
}

// Philips CoAP envelope: 8 ASCII counter digits, padded CBC data in hex, SHA-256 in hex.
static bool transform(const char *counter, unsigned char *data, size_t size, int mode)
{
    const size_t length = sizeof(philips_prefix) - 1;
    unsigned char input[sizeof(philips_prefix) - 1 + 8], hash[16];
    memcpy(input, philips_prefix, length);
    memcpy(input + length, counter, 8);
    if (mbedtls_md5(input, length+8, hash)) return false;
    char material[32];
    hex(material, hash, sizeof(hash));
    unsigned char *key = (unsigned char *)material;
    mbedtls_aes_context ctx;
    mbedtls_aes_init(&ctx);
    int rc = mode == MBEDTLS_AES_ENCRYPT ? mbedtls_aes_setkey_enc(&ctx, key, 128)
                                         : mbedtls_aes_setkey_dec(&ctx, key, 128);
    if (!rc) rc = mbedtls_aes_crypt_cbc(&ctx, mode, size, key + 16, data, data);
    mbedtls_aes_free(&ctx);
    return !rc;
}

static bool decode(char *data, int len)
{
    if (len < 104 || (len-72) % 32 || strspn(data, "0123456789ABCDEF") != (size_t)len) return false;
    char expected[64];
    if (!digest(data, len-64, expected) || memcmp(expected, data+len-64, 64)) return false;
    unsigned char *plain = (unsigned char *)data + 8;
    int n = (len-72)/2;
    for (int i = 0; i < n; ++i) {
        char byte[] = {data[8+2*i], data[9+2*i], 0};
        plain[i] = strtoul(byte, NULL, 16);
    }
    if (!transform(data, plain, n, MBEDTLS_AES_DECRYPT)) return false;
    int pad = plain[n-1];
    if (!pad || pad > 16) return false;
    for (int i = n-pad; i < n; ++i) if (plain[i] != pad) return false;
    plain[n-pad] = 0;
    return true;
}

static bool parse_status(device_t *d, const char *json)
{
    cJSON *root = cJSON_Parse(json);
    cJSON *state = cJSON_GetObjectItemCaseSensitive(cJSON_GetObjectItemCaseSensitive(root, "state"), "reported");
    const char *model = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(state, "modelid"));
    const char *value = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(state, "pwr"));
    bool found = model && (!strcmp(model, "AC2958") || !strncmp(model, "AC2958/", 7)) &&
                 strlen(model) < sizeof(d->model) && value && (!strcmp(value, "0") || !strcmp(value, "1"));
    if (found) {
        cJSON *pm = cJSON_GetObjectItemCaseSensitive(state, "pm25");
        d->pm = cJSON_IsNumber(pm) ? pm->valueint : -1;
        d->power = value[0] == '1';
        strlcpy(d->model, model, sizeof(d->model));
    }
    cJSON_Delete(root);
    return found;
}

static bool local_host(uint32_t addr, const esp_netif_ip_info_t *net)
{
    uint32_t mask = net->netmask.addr, host = addr & ~mask;
    return mask && host && host != ~mask && addr != net->ip.addr &&
           (addr & mask) == (net->ip.addr & mask) && (ntohl(addr) >> 24) < 224;
}

// Cancel each one-shot observation using the same endpoint, token and URI.
static int exchange_coap(int fd, const esp_netif_ip_info_t *net, struct sockaddr_in *peer,
                         const char *path, const char *body, char *buf)
{
    bool broadcast = peer->sin_addr.s_addr == INADDR_BROADCAST ||
                     peer->sin_addr.s_addr == (net->ip.addr | ~net->netmask.addr);
    bool sync = !strcmp(path, "sync");
    if (broadcast && body && !sync) return -1;
    unsigned char token[4];
    esp_fill_random(token, sizeof(token));
    unsigned char req[640] = {0x54, body ? 2 : 1};
    esp_fill_random(req + 2, 2);
    memcpy(req + 4, token, 4);
    int n = 8;
    if (!body) req[n++] = 0x60; // Philips status requires Observe=0.
    req[n++] = body ? 0xb3 : 0x53;
    memcpy(req+n, "sys\003dev", 7);
    n += 7;
    req[n++] = strlen(path);
    memcpy(req+n, path, strlen(path));
    n += strlen(path);
    if (body) {
        if (strlen(body) >= sizeof(req)-n) return -1;
        req[n++] = 0xff;
        memcpy(req+n, body, strlen(body));
        n += strlen(body);
    }
    if (sendto(fd, req, n, 0, (struct sockaddr *)peer, sizeof(*peer)) != n) return -1;
    int64_t until = esp_timer_get_time() + (broadcast ? 1600000 : 3000000);
    while (esp_timer_get_time() < until) {
        struct sockaddr_in from;
        socklen_t size = sizeof(from);
        int got = recvfrom(fd, buf, PACKET-1, 0, (struct sockaddr *)&from, &size);
        if (got < 10 || from.sin_port != peer->sin_port || !local_host(from.sin_addr.s_addr, net) ||
            (!broadcast && peer->sin_addr.s_addr != from.sin_addr.s_addr) ||
            (buf[0] & 0xcf) != 0x44 || (buf[1] & 0xe0) != 0x40 || memcmp(buf+4, token, 4)) continue;
        int pos = 8;
        while (pos < got && (unsigned char)buf[pos] != 0xff) {
            unsigned char opt = buf[pos++];
            int delta = opt >> 4, length = opt & 15;
            if (delta == 15 || length == 15) return -1;
            pos += delta == 14 ? 2 : delta == 13;
            if (length >= 13 && pos + (length == 14) >= got) return -1;
            if (length == 13) length = 13 + (unsigned char)buf[pos++];
            else if (length == 14) {
                length = 269 + 256 * (unsigned char)buf[pos] + (unsigned char)buf[pos+1];
                pos += 2;
            }
            pos += length;
        }
        if (++pos >= got) continue;
        int bytes = got-pos;
        memmove(buf, buf+pos, bytes);
        buf[bytes] = 0;
        if (sync && (bytes != 8 || strspn(buf, "0123456789ABCDEFabcdef") != 8)) continue;
        if (!body && (bytes < 104 || (bytes-72)%32 || strspn(buf, "0123456789ABCDEF") != (size_t)bytes)) continue;
        *peer = from;
        if (!body) {
            esp_fill_random(req + 2, 2);
            memmove(req + 10, req + 9, n - 9);
            req[8] = 0x61;
            req[9] = 1;
            sendto(fd, req, n + 1, 0, (struct sockaddr *)peer, sizeof(*peer));
        }
        return bytes;
    }
    return -1;
}

static bool philips_sync(int fd, const esp_netif_ip_info_t *net, struct sockaddr_in *peer, char *buf)
{
    char counter[9];
    snprintf(counter, sizeof(counter), "%08X", (unsigned)esp_random());
    return exchange_coap(fd, net, peer, "sync", counter, buf) == 8;
}

static int philips_status(int fd, const esp_netif_ip_info_t *net, struct sockaddr_in *peer, char *buf)
{
    int len = exchange_coap(fd, net, peer, "status", NULL, buf);
    if (len < 0 && local_host(peer->sin_addr.s_addr, net)) {
        ESP_LOGI("purifier", "Retrying direct Philips status");
        philips_sync(fd, net, peer, buf);
        len = exchange_coap(fd, net, peer, "status", NULL, buf);
    }
    return len;
}

static bool set_power(int fd, const esp_netif_ip_info_t *net, struct sockaddr_in *peer,
                      char *buf, int on)
{
    if (!philips_sync(fd, net, peer, buf)) return false;
    char body[512];
    snprintf(body, 9, "%08X", (unsigned)strtoul(buf, NULL, 16) + 1);
    unsigned char plain[192];
    int n = snprintf((char *)plain, sizeof(plain),
        "{\"state\":{\"desired\":{\"CommandType\":\"app\",\"DeviceId\":\"\",\"EnduserId\":\"\",\"pwr\":\"%d\"}}}", on);
    if (n < 0 || n >= sizeof(plain)) return false;
    int pad = 16 - n % 16;
    memset(plain+n, pad, pad);
    n += pad;
    if (!transform(body, plain, n, MBEDTLS_AES_ENCRYPT)) return false;
    hex(body+8, plain, n);
    if (!digest(body, 8+2*n, body+8+2*n)) return false;
    body[72+2*n] = 0;
    if (exchange_coap(fd, net, peer, "control", body, buf) < 0) return false;
    cJSON *reply = cJSON_Parse(buf);
    const char *result = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(reply, "status"));
    bool ok = result && !strcmp(result, "success");
    cJSON_Delete(reply);
    return ok;
}

typedef struct {
    unsigned char token[16], key[16], iv[16], id[4];
    uint32_t stamp;
    int64_t started;
} mi_session_t;

static cJSON *mi_call(int fd, struct sockaddr_in *peer, mi_session_t *session, unsigned char *packet,
                      const char *method, const char *params)
{
    unsigned id = esp_random() % 999999 + 1;
    unsigned char *body = packet + 32;
    int n = snprintf((char *)body, 512, "{\"id\":%u,\"method\":\"%s\",\"params\":%s}", id, method, params);
    if (n < 0 || n >= 512) return NULL;
    int pad = 16 - n%16;
    memset(body+n, pad, pad);
    n += pad;
    unsigned char iv[16];
    memcpy(iv, session->iv, 16);
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    int rc = mbedtls_aes_setkey_enc(&aes, session->key, 128);
    if (!rc) rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_ENCRYPT, n, iv, body, body);
    mbedtls_aes_free(&aes);
    if (rc) return NULL;
    n += 32;
    uint32_t header[] = {htonl(0x21310000U | n), 0, 0,
        htonl(session->stamp + (uint32_t)((esp_timer_get_time() - session->started)/1000000))};
    memcpy(packet, header, 16);
    memcpy(packet+8, session->id, 4);
    memcpy(packet+16, session->token, 16);
    unsigned char sum[16];
    if (mbedtls_md5(packet, n, sum)) return NULL;
    memcpy(packet+16, sum, 16);
    if (sendto(fd, packet, n, 0, (struct sockaddr *)peer, sizeof(*peer)) != n) return NULL;
    int64_t until = esp_timer_get_time() + 2000000;
    while (esp_timer_get_time() < until) {
        struct sockaddr_in from;
        socklen_t size = sizeof(from);
        int len = recvfrom(fd, packet, PACKET, 0, (struct sockaddr *)&from, &size);
        if (len < 48 || len%16 || peer->sin_addr.s_addr != from.sin_addr.s_addr ||
            peer->sin_port != from.sin_port || packet[0] != 0x21 || packet[1] != 0x31 ||
            packet[2]*256 + packet[3] != len || memcmp(packet+8, session->id, 4)) continue;
        unsigned char received[16];
        memcpy(received, packet+16, 16);
        memcpy(packet+16, session->token, 16);
        if (mbedtls_md5(packet, len, sum) || memcmp(sum, received, 16)) continue;
        memcpy(iv, session->iv, 16);
        mbedtls_aes_init(&aes);
        rc = mbedtls_aes_setkey_dec(&aes, session->key, 128);
        if (!rc) rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, len-32, iv, body, body);
        mbedtls_aes_free(&aes);
        if (rc) return NULL;
        pad = packet[len-1];
        if (!pad || pad > 16) return NULL;
        for (int i = len-pad; i < len; i++) if (packet[i] != pad) return NULL;
        packet[len-pad] = 0;
        cJSON *root = cJSON_Parse((char *)body);
        if (cJSON_GetNumberValue(cJSON_GetObjectItem(root, "id")) == id) {
            cJSON *result = cJSON_DetachItemFromObject(root, "result");
            cJSON_Delete(root);
            return result;
        }
        cJSON_Delete(root);
    }
    return NULL;
}

static bool mi_model(const char *model)
{
    return model && (!strcmp(model, "zhimi.airpurifier.ma4") || !strcmp(model, "zhimi.airpurifier.mb3") ||
                     !strcmp(model, "zhimi.airpurifier.mb3a") || !strcmp(model, "zhimi.airp.mb3a"));
}

static bool mi_status(device_t *d, cJSON *properties)
{
    cJSON *p;
    d->power = READ;
    d->pm = -1;
    cJSON_ArrayForEach(p, properties) {
        if (cJSON_GetNumberValue(cJSON_GetObjectItem(p, "code")) != 0) continue;
        double service = cJSON_GetNumberValue(cJSON_GetObjectItem(p, "siid"));
        double property = cJSON_GetNumberValue(cJSON_GetObjectItem(p, "piid"));
        cJSON *v = cJSON_GetObjectItem(p, "value");
        if (service == 2 && property == 2 && cJSON_IsBool(v)) d->power = cJSON_IsTrue(v);
        if (service == 3 && property == 6 && cJSON_IsNumber(v)) d->pm = v->valueint;
    }
    return d->power != READ;
}

static const char *query_mi(device_t *d, int fd, struct sockaddr_in *peer, const esp_netif_ip_info_t *net,
                            unsigned char *packet, mi_session_t *session)
{
    peer->sin_port = htons(54321);
    memset(packet, 0xff, 32);
    memcpy(packet, "\x21\x31\x00\x20", 4);
    if (sendto(fd, packet, 32, 0, (struct sockaddr *)peer, sizeof(*peer)) != 32) return "Mi discovery failed";
    int64_t until = esp_timer_get_time() + 2000000;
    for (;;) {
        if (esp_timer_get_time() >= until) return "No Mi reply. Enter local IP";
        struct sockaddr_in from;
        socklen_t size = sizeof(from);
        int count = recvfrom(fd, packet, PACKET, 0, (struct sockaddr *)&from, &size);
        if (count != 32 || memcmp(packet, "\x21\x31\x00\x20", 4) || from.sin_port != peer->sin_port ||
            !local_host(from.sin_addr.s_addr, net) || (d->ip[0] && peer->sin_addr.s_addr != from.sin_addr.s_addr)) continue;
        *peer = from;
        break;
    }
    inet_ntop(AF_INET, &peer->sin_addr, d->ip, sizeof(d->ip));
    if (strlen(mi_token) != 32) return "Mi candidate. Set local token";
    memcpy(session->id, packet+8, 4);
    memcpy(&session->stamp, packet+12, 4);
    session->stamp = ntohl(session->stamp);
    session->started = esp_timer_get_time();
    for (int i = 0; i < 16; i++) {
        char byte[] = {mi_token[2*i], mi_token[2*i+1], 0};
        session->token[i] = strtoul(byte, NULL, 16);
    }
    if (mbedtls_md5(session->token, 16, session->key)) return "Mi setup failed";
    memcpy(packet, session->key, 16);
    memcpy(packet+16, session->token, 16);
    if (mbedtls_md5(packet, 32, session->iv))
        return "Mi setup failed";
    cJSON *info = mi_call(fd, peer, session, packet, "miIO.info", "[]");
    const char *model = cJSON_GetStringValue(cJSON_GetObjectItem(info, "model"));
    bool match = mi_model(model) && (d->power == READ || !strcmp(model, d->model));
    if (match) strlcpy(d->model, model, sizeof(d->model));
    cJSON_Delete(info);
    if (!match) return "Check Mi 3/3H IP and token";
    int desired = d->power;
    if (desired != READ) {
        char command[96];
        snprintf(command, sizeof(command), "[{\"did\":\"power\",\"siid\":2,\"piid\":2,\"value\":%s}]",
                 desired ? "true" : "false");
        cJSON *reply = mi_call(fd, peer, session, packet, "set_properties", command);
        bool ok = cJSON_GetNumberValue(cJSON_GetObjectItem(cJSON_GetArrayItem(reply, 0), "code")) == 0;
        cJSON_Delete(reply);
        if (!ok) return "Mi control failed. Refresh";
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    cJSON *values = mi_call(fd, peer, session, packet, "get_properties",
        "[{\"did\":\"power\",\"siid\":2,\"piid\":2},{\"did\":\"aqi\",\"siid\":3,\"piid\":6}]");
    bool ok = mi_status(d, values) && (desired == READ || d->power == desired);
    cJSON_Delete(values);
    return ok ? NULL : "Mi status not confirmed";
}

typedef struct {
    uint32_t addr[6];
    int count;
} candidates_t;

static void cached_philips(void *arg)
{
    // Philips DHCP vendor hints are only candidates, never authorization to send controls.
    static const uint8_t vendors[][3] = {
        {0x68,0x79,0xc4}, {0xb0,0xf8,0x93}, {0x04,0x78,0x63}, {0x84,0x9d,0xc2}, {0x80,0xa0,0x36},
    };
    candidates_t *list = arg;
    for (int i = 0; i < ARP_TABLE_SIZE && list->count < 4; ++i) {
        ip4_addr_t *ip;
        struct netif *iface;
        struct eth_addr *mac;
        if (!etharp_get_entry(i, &ip, &iface, &mac)) continue;
        for (int j = 0; j < sizeof(vendors)/sizeof(vendors[0]); ++j) {
            if (!memcmp(mac->addr, vendors[j], 3)) {
                list->addr[list->count++] = ip->addr;
                break;
            }
        }
    }
}

static const char *find_philips(device_t *d, int fd, const esp_netif_ip_info_t *net, char *buf)
{
    candidates_t list = {0};
    struct in_addr saved_addr = {0};
    if (inet_pton(AF_INET, philips_ip, &saved_addr) == 1 && local_host(saved_addr.s_addr, net)) {
        list.addr[list.count++] = saved_addr.s_addr;
        strlcpy(d->ip, philips_ip, sizeof(d->ip));
    }
    tcpip_callback_wait(cached_philips, &list);
    int direct = list.count;
    list.addr[list.count++] = net->ip.addr | ~net->netmask.addr;
    list.addr[list.count++] = INADDR_BROADCAST;
    bool incompatible = false;
    for (int i = 0; i < list.count; ++i) {
        if (i < direct && (!local_host(list.addr[i], net) || (i && list.addr[i] == saved_addr.s_addr))) continue;
        struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(5683)};
        peer.sin_addr.s_addr = list.addr[i];
        bool synced = philips_sync(fd, net, &peer, buf);
        if (!synced && i < direct && list.addr[i] != saved_addr.s_addr) continue;
        int len = philips_status(fd, net, &peer, buf);
        if (len < 0) continue;
        if (!decode(buf, len) || !parse_status(d, buf+8)) {
            incompatible = true;
            continue;
        }
        inet_ntop(AF_INET, &peer.sin_addr, d->ip, sizeof(d->ip));
        return NULL;
    }
    if (incompatible) return "No verified Philips AC2958";
    return d->ip[0] ? "No reply. Tap Refresh to retry" : "No reply. Check Wi-Fi, then Find";
}

static const char *query(device_t *d, int fd, char *buf)
{
    esp_netif_ip_info_t net;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!sta || !widget_has_ip() || esp_netif_get_ip_info(sta, &net) != ESP_OK) return "Connect to Wi-Fi first";
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(5683)};
    bool discover = !d->ip[0];
    int yes = 1;
    struct timeval wait = {.tv_usec = 250000};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait))) return "Socket error";
    if (discover) {
        peer.sin_addr.s_addr = INADDR_BROADCAST;
        if (setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes))) return "Enter local IP";
    } else if (inet_pton(AF_INET, d->ip, &peer.sin_addr) != 1 || !local_host(peer.sin_addr.s_addr, &net)) {
        return "Enter an IP on this Wi-Fi network";
    }
    if (mi) {
        mi_session_t session = {0};
        const char *message = query_mi(d, fd, &peer, &net, (unsigned char *)buf, &session);
        mbedtls_platform_zeroize(&session, sizeof(session));
        return message;
    }
    if (discover) {
        const char *message = find_philips(d, fd, &net, buf);
        ESP_LOGI("purifier", "Philips discovery: %s", message ? message : "AC2958 verified");
        return message;
    }
    int desired = d->power;
    char previous[32];
    strlcpy(previous, d->model, sizeof(previous));
    int len = philips_status(fd, &net, &peer, buf);
    if (len < 0) return "No reply. Tap Find to reconnect";
    inet_ntop(AF_INET, &peer.sin_addr, d->ip, sizeof(d->ip));
    if (!decode(buf, len) || !parse_status(d, buf+8)) return "No verified Philips AC2958";
    if (desired != READ && desired != d->power) {
        if (strcmp(previous, d->model)) return "Device changed. Reconnect";
        bool accepted = set_power(fd, &net, &peer, buf, desired);
        for (int attempt = 0; attempt < 3; ++attempt) {
            vTaskDelay(pdMS_TO_TICKS(600 * (attempt + 1)));
            len = exchange_coap(fd, &net, &peer, "status", NULL, buf);
            if (len < 0) continue;
            if (!decode(buf, len) || !parse_status(d, buf+8) || strcmp(previous, d->model))
                return "Device changed. Reconnect";
            if (d->power == desired) return NULL;
            if (!accepted && attempt == 0) accepted = set_power(fd, &net, &peer, buf, desired);
        }
        return accepted ? "Power not confirmed. Refresh" : "Control failed. Refresh";
    }
    return NULL;
}

void purifier_save_pending(void)
{
    // Flash writes must run on an internal stack, not the PSRAM discovery task.
    for (int i = 0; i < 2; ++i) {
        char ip[sizeof(current.ip)];
        portENTER_CRITICAL(&ip_lock);
        memcpy(ip, pending_ip[i], sizeof(ip));
        pending_ip[i][0] = 0;
        portEXIT_CRITICAL(&ip_lock);
        if (!ip[0]) continue;
        nvs_handle_t h;
        if (nvs_open("purifier", NVS_READWRITE, &h) == ESP_OK) {
            if (nvs_set_str(h, i ? "mi_ip" : "ip", ip) == ESP_OK) nvs_commit(h);
            nvs_close(h);
        }
    }
}

static void worker(void *unused)
{
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        device_t result = request;
        char *buf = heap_caps_malloc(PACKET, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        int fd = buf ? socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP) : -1;
        result.message = !buf ? "Packet buffer unavailable" :
                         fd < 0 ? "No free socket. Retry" : query(&result, fd, buf);
        if (fd >= 0) close(fd);
        if (buf) mbedtls_platform_zeroize(buf, PACKET);
        free(buf);
        if (!result.message && request.power == READ) {
            portENTER_CRITICAL(&ip_lock);
            memcpy(pending_ip[mi], result.ip, sizeof(result.ip));
            portEXIT_CRITICAL(&ip_lock);
        }
        ESP_LOGI("purifier", "%s query complete, stack free=%u", mi ? "Mi" : "Philips",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL));
        xQueueOverwrite(replies, &result);
    }
}

static void lock_ui(bool locked)
{
    busy = locked;
    for (int i = 0; i < 2; ++i) lv_obj_set_state(selector[i], LV_STATE_DISABLED, locked);
    lv_obj_set_state(auth, LV_STATE_DISABLED, locked);
    lv_obj_set_state(address, LV_STATE_DISABLED, locked);
    lv_obj_set_state(find, LV_STATE_DISABLED, locked);
    lv_obj_set_state(connect_btn, LV_STATE_DISABLED, locked);
    lv_obj_set_state(power, LV_STATE_DISABLED, locked || current.message || !current.model[0]);
}

static void start_query(lv_obj_t *target)
{
    if (busy || !discovery) return;
    if (!mi) auto_find = false;
    request = current;
    request.power = target == power ? !current.power : READ;
    strlcpy(request.ip, target == find ? "" : lv_textarea_get_text(address), sizeof(request.ip));
    if (target == power && (current.message || !current.model[0] || strcmp(request.ip, current.ip))) return;
    if (target != find && !request.ip[0]) {
        lv_label_set_text(status, "Enter an IP or tap Find");
        return;
    }
    lock_ui(true);
    lv_label_set_text(status, target == find ? "Looking on Wi-Fi..." : "Checking purifier...");
    xTaskNotifyGive(discovery);
}

static void run(lv_event_t *event)
{
    start_query(lv_event_get_target(event));
}

static void render(void)
{
    lv_obj_set_hidden(auth, !mi);
    lv_textarea_set_text(address, current.ip);
    lv_textarea_set_placeholder_text(address, mi ? "Mi 3/3H IP" : "Philips AC2958 IP");
    lv_label_set_text(lv_obj_get_child(power, 0), "Unavailable");
    if (current.message) lv_label_set_text(status, current.message);
    else if (!current.model[0]) lv_label_set_text(status, "Find on Wi-Fi or enter local IP");
    else {
        char air[24] = "";
        if (current.pm >= 0) snprintf(air, sizeof(air), "   PM2.5: %d", current.pm);
        lv_label_set_text_fmt(status, "%s   %s%s", mi ? "Mi 3/3H" : current.model, current.power ? "On" : "Off", air);
        lv_label_set_text(lv_obj_get_child(power, 0), current.power ? "Turn off" : "Turn on");
    }
    lock_ui(false);
}

static void poll_purifier(lv_timer_t *timer)
{
    if (busy && xQueueReceive(replies, &current, 0) == pdTRUE) {
        if (!mi && !current.message) strlcpy(philips_ip, current.ip, sizeof(philips_ip));
        render();
    }
    if (auto_find && !busy && !mi && !keyboard && !lv_obj_is_hidden(panel) && widget_has_ip()) {
        auto_find = false;
        start_query(find);
    }
}

static void select_device(lv_event_t *event)
{
    if (busy) return;
    saved[mi] = current;
    mi = lv_event_get_target(event) == selector[1];
    current = saved[mi];
    for (int i = 0; i < 2; ++i)
        lv_obj_set_style_bg_color(selector[i], lv_color_hex(i == mi ? 0x126AAA : 0x28354A), 0);
    render();
}

static void edit(lv_event_t *event)
{
    if (lv_event_get_code(event) == LV_EVENT_CLICKED) {
        if (busy || keyboard) return;
        keyboard = lv_keyboard_create(panel);
        lv_keyboard_set_textarea(keyboard, address);
        lv_obj_set_size(keyboard, 320, 140);
        lv_obj_align(keyboard, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_add_event_cb(keyboard, edit, LV_EVENT_READY, NULL);
        lv_obj_add_event_cb(keyboard, edit, LV_EVENT_CANCEL, NULL);
        editing_key = mi && lv_event_get_target(event) == auth;
        lv_obj_set_y(address, 4);
        lv_obj_set_hidden(selector[0], true);
        lv_obj_set_hidden(selector[1], true);
        lv_obj_set_hidden(auth, true);
        if (editing_key) {
            lv_textarea_set_text(address, "");
            lv_textarea_set_password_mode(address, true);
            lv_textarea_set_max_length(address, 32);
            lv_textarea_set_accepted_chars(address, "0123456789abcdefABCDEF");
            lv_textarea_set_placeholder_text(address, "Mi token (32 hex)");
        }
        lv_keyboard_set_mode(keyboard, editing_key ? LV_KEYBOARD_MODE_TEXT_LOWER : LV_KEYBOARD_MODE_NUMBER);
        lv_obj_set_state(power, LV_STATE_DISABLED, true);
    } else {
        lv_obj_set_hidden(keyboard, true);
        lv_keyboard_set_textarea(keyboard, NULL);
        lv_obj_delete_async(keyboard);
        keyboard = NULL;
        lv_obj_set_y(address, 49);
        lv_obj_set_hidden(selector[0], false);
        lv_obj_set_hidden(selector[1], false);
        lv_obj_set_hidden(auth, !mi);
        if (editing_key) {
            const char *value = lv_textarea_get_text(address);
            if (lv_event_get_code(event) == LV_EVENT_READY) {
                current.model[0] = 0;
                if (strlen(value) != 32) current.message = "Mi requires 32 hex digits";
                else {
                    mbedtls_platform_zeroize(mi_token, sizeof(mi_token));
                    strlcpy(mi_token, value, sizeof(mi_token));
                    current.message = "Token in RAM. Tap Refresh";
                }
            }
            lv_textarea_set_text(address, "");
            lv_textarea_set_password_mode(address, false);
            lv_textarea_set_max_length(address, 15);
            lv_textarea_set_accepted_chars(address, "0123456789.");
            editing_key = false;
            render();
            return;
        }
        if (lv_event_get_code(event) == LV_EVENT_CANCEL) lv_textarea_set_text(address, current.ip);
        if (strcmp(lv_textarea_get_text(address), current.ip)) {
            current.model[0] = 0;
            lv_label_set_text(status, "Tap Refresh to connect");
        }
        lock_ui(false);
    }
}

static lv_obj_t *button(const char *title, int x, int y, int width, lv_event_cb_t cb)
{
    lv_obj_t *b = lv_button_create(panel);
    lv_obj_set_size(b, width, 38);
    lv_obj_set_pos(b, x, y);
    lv_obj_t *label = lv_label_create(b);
    lv_label_set_text(label, title);
    lv_obj_center(label);
    lv_obj_add_event_cb(b, cb, LV_EVENT_CLICKED, NULL);
    return b;
}

void purifier_create(lv_obj_t *page)
{
    panel = page;
    replies = xQueueCreate(1, sizeof(device_t));
    if (replies && xTaskCreateWithCaps(worker, "purifier", 8192, NULL, 3, &discovery,
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
        discovery = NULL;
    nvs_handle_t h;
    if (nvs_open("purifier", NVS_READONLY, &h) == ESP_OK) {
        for (int i = 0; i < 2; ++i) {
            size_t size = sizeof(saved[i].ip);
            if (nvs_get_str(h, i ? "mi_ip" : "ip", saved[i].ip, &size) != ESP_OK) saved[i].ip[0] = 0;
        }
        nvs_close(h);
    }
    current = saved[0];
    strlcpy(philips_ip, current.ip, sizeof(philips_ip));
    auto_find = true;
    selector[0] = button("Philips", 10, 4, 108, select_device);
    selector[1] = button("Mi 3/3H", 125, 4, 106, select_device);
    lv_obj_set_style_bg_color(selector[1], lv_color_hex(0x28354A), 0);
    auth = button("Token", 238, 4, 72, edit);
    lv_obj_set_hidden(auth, true);
    address = lv_textarea_create(page);
    lv_textarea_set_one_line(address, true);
    lv_textarea_set_max_length(address, 15);
    lv_textarea_set_accepted_chars(address, "0123456789.");
    lv_textarea_set_placeholder_text(address, "Philips AC2958 IP");
    lv_textarea_set_text(address, current.ip);
    lv_obj_set_size(address, 205, 40);
    lv_obj_set_pos(address, 10, 49);
    lv_obj_add_event_cb(address, edit, LV_EVENT_CLICKED, NULL);
    find = button("Find", 224, 50, 85, run);
    connect_btn = button("Refresh", 12, 146, 140, run);
    power = button("Unavailable", 166, 146, 140, run);
    status = lv_label_create(page);
    lv_obj_set_width(status, 310);
    lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(status, LV_ALIGN_TOP_MID, 0, 102);
    lv_label_set_text(status, discovery ? "Find on Wi-Fi or enter local IP" : "Purifier unavailable");
    lock_ui(!discovery);
    if (discovery) lv_timer_create(poll_purifier, 200, NULL);
}
