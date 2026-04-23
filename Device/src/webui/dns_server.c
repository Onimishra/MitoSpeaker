// dns_server.c — see dns_server.h for scope.
//
// Minimal "resolve everything to us" DNS responder. Parses just enough
// of the query to find the end of the question section, then appends a
// single compressed-name A-record answer pointing at the AP IP. We only
// answer A (type 1) queries; anything else (AAAA / MX / TXT) gets a
// response with ANCOUNT=0 so the client moves on fast instead of
// retrying / timing out.
//
// Shutdown uses SO_RCVTIMEO so the task wakes at most every 500 ms and
// checks the running flag — avoids the "vTaskDelete on a task inside
// lwIP" hazard that can leak socket resources on hot reconfigure.
//
// Based loosely on IDF's captive_portal example but trimmed: no rule
// table, no if_key indirection, no string-format of sender addrs, no
// per-query INFO log.

#include "dns_server.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include <errno.h>
#include <string.h>
#include <sys/param.h>

#define DNS_PORT            53
#define DNS_BUF_LEN        512   // UDP DNS max (before EDNS0)
#define DNS_RECV_TIMEOUT_MS 500
#define DNS_TASK_STACK     4096
#define DNS_TASK_PRIO         5

#define DNS_QTYPE_A         1

#define DNS_FLAG_QR         0x8000  // response
#define DNS_FLAG_AA         0x0400  // authoritative answer
#define DNS_FLAG_OPCODE     0x7800

// Portal IP: our AP gateway (also 192.168.4.1). Hardcoded — if the AP
// subnet is ever made configurable, derive this from the netif.
#define PORTAL_IP_B0        192
#define PORTAL_IP_B1        168
#define PORTAL_IP_B2          4
#define PORTAL_IP_B3          1

#pragma pack(push, 1)
typedef struct {
    uint16_t id;
    uint16_t flags;
    uint16_t qd_count;
    uint16_t an_count;
    uint16_t ns_count;
    uint16_t ar_count;
} dns_header_t;
#pragma pack(pop)

static const char *TAG = "dns";

static volatile bool s_running;
static TaskHandle_t  s_task;
static int           s_sock = -1;

// Walk the QNAME (length-prefixed labels terminated by a zero byte).
// Returns the offset just past the terminator, or -1 if malformed.
// Note: we reject name-compression pointers in the question section —
// valid queries don't use them.
static int skip_qname(const uint8_t *buf, int len, int pos) {
    while (pos < len) {
        uint8_t lbl = buf[pos];
        if (lbl == 0) return pos + 1;
        if ((lbl & 0xC0) != 0) return -1;    // compression pointer / reserved
        pos += 1 + lbl;
    }
    return -1;
}

// Build a response in-place: copy header + question, flip QR, append
// one A answer. Returns response length, or -1 if we couldn't produce
// anything useful (leave non-A queries with ANCOUNT=0, still a valid
// reply — we return that length, not -1).
static int build_response(uint8_t *buf, int len, int buf_cap) {
    if (len < (int)sizeof(dns_header_t)) return -1;

    dns_header_t *h = (dns_header_t *)buf;
    uint16_t flags = ntohs(h->flags);
    if (flags & DNS_FLAG_QR)        return -1;   // already a response
    if (flags & DNS_FLAG_OPCODE)    return -1;   // non-standard query
    uint16_t qd = ntohs(h->qd_count);
    if (qd != 1) return -1;                      // keep it simple: one question

    int q_start = sizeof(dns_header_t);
    int q_name_end = skip_qname(buf, len, q_start);
    if (q_name_end < 0) return -1;
    if (q_name_end + 4 > len) return -1;         // need 2B type + 2B class

    uint16_t qtype = ((uint16_t)buf[q_name_end]     << 8) | buf[q_name_end + 1];
    int q_end = q_name_end + 4;

    // Flip into a response header. AA=1 (we're authoritative for this
    // captive universe). RCODE=0 / NOERROR regardless of qtype; we just
    // omit answers when we don't want to answer.
    uint16_t out_flags = DNS_FLAG_QR | DNS_FLAG_AA;
    h->flags = htons(out_flags);
    h->ns_count = 0;
    h->ar_count = 0;

    if (qtype != DNS_QTYPE_A) {
        // AAAA and friends: respond with ANCOUNT=0 so the client
        // immediately tries A (no timeout stall).
        h->an_count = 0;
        return q_end;
    }

    // Append a single A answer after the question.
    // Format: [ptr to name @ 0x0c][type=1][class=1][ttl=60][rdlen=4][ipv4].
    int a_len = 2 + 2 + 2 + 4 + 2 + 4;
    if (q_end + a_len > buf_cap) return -1;

    uint8_t *a = buf + q_end;
    a[0] = 0xC0; a[1] = 0x0C;                    // name pointer -> 0x0C
    a[2] = 0x00; a[3] = 0x01;                    // TYPE=A
    a[4] = 0x00; a[5] = 0x01;                    // CLASS=IN
    a[6] = 0x00; a[7] = 0x00; a[8] = 0x00; a[9] = 60;  // TTL=60 s
    a[10] = 0x00; a[11] = 0x04;                  // RDLENGTH=4
    a[12] = PORTAL_IP_B0; a[13] = PORTAL_IP_B1;
    a[14] = PORTAL_IP_B2; a[15] = PORTAL_IP_B3;

    h->an_count = htons(1);
    return q_end + a_len;
}

static void dns_task(void *arg) {
    (void)arg;
    ESP_LOGI(TAG, "DNS hijack task started on :%d", DNS_PORT);

    uint8_t buf[DNS_BUF_LEN];
    while (s_running) {
        struct sockaddr_in src;
        socklen_t src_len = sizeof(src);
        int n = recvfrom(s_sock, buf, sizeof(buf), 0,
                         (struct sockaddr *)&src, &src_len);
        if (n < 0) {
            // Timeout is expected (how we poll s_running); other errors
            // during teardown are also benign.
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            if (!s_running) break;
            ESP_LOGW(TAG, "recvfrom errno=%d", errno);
            continue;
        }
        int out = build_response(buf, n, sizeof(buf));
        if (out <= 0) continue;
        int sent = sendto(s_sock, buf, out, 0,
                          (struct sockaddr *)&src, src_len);
        if (sent < 0) {
            ESP_LOGW(TAG, "sendto errno=%d", errno);
        }
    }

    ESP_LOGI(TAG, "DNS hijack task exiting");
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t dns_server_start(void) {
    if (s_running) return ESP_OK;

    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_sock < 0) {
        ESP_LOGE(TAG, "socket() errno=%d", errno);
        return ESP_FAIL;
    }

    struct timeval to = { .tv_sec = 0, .tv_usec = DNS_RECV_TIMEOUT_MS * 1000 };
    setsockopt(s_sock, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof(to));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(DNS_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        ESP_LOGE(TAG, "bind() errno=%d", errno);
        close(s_sock);
        s_sock = -1;
        return ESP_FAIL;
    }

    s_running = true;
    BaseType_t ok = xTaskCreate(dns_task, "dns_hijack",
                                DNS_TASK_STACK, NULL, DNS_TASK_PRIO, &s_task);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "xTaskCreate failed");
        s_running = false;
        close(s_sock);
        s_sock = -1;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void dns_server_stop(void) {
    if (!s_running && s_sock < 0) return;

    s_running = false;
    // Wait for the task to exit on its own — it wakes on the recv
    // timeout, sees !s_running, and self-deletes. Polling here rather
    // than vTaskDelete()ing it is what keeps lwIP happy.
    for (int i = 0; i < 20 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    if (s_task != NULL) {
        ESP_LOGW(TAG, "DNS task didn't exit in 1 s; deleting forcibly");
        vTaskDelete(s_task);
        s_task = NULL;
    }
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
}
