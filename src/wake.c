/*
 * Wake from fully off: the console powers on when one of its paired controllers pages it.
 * The ESP32 briefly takes the controller's Bluetooth address and sends HCI Create Connection
 * to the console over VHCI (no Bluetooth host stack involved).
 *
 * Adapted from indieisaconcept/wake-on-pad (MIT), which adapted the PlayStation wake
 * sequence from FreeTHX/wakepsx-on-bt (MIT). See THIRD_PARTY_LICENSES.
 *
 * Because the keyboard runs the Bluedroid host stack with the ESP32's own address,
 * a wake request is stored in RTC memory and the chip restarts. On the next boot the
 * wake runs before Bluedroid starts, then the keyboard starts normally.
 */
#include <string.h>
#include <stdio.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_bt.h"

#include "app.h"

static const char *TAG = "wake";

#define WAKE_MAGIC          0x50533557u   /* "PS5W" */
#define POSTWAKE_MAGIC      0x50533541u   /* "PS5A": wake done, restarted for a clean Bluetooth start */
#define VHCI_WARMUP_MS      200
#define VHCI_TX_POLL_MS     10
#define VHCI_TX_POLL_MAX    50
#define PAGE_TIMEOUT_MS     6000          /* BT page timeout is 5.12 s */
#define HCI_BR_PACKET_TYPE  0xCC18        /* DM1|DH1|DM3|DH3|DM5|DH5 */

#define OP_RESET            0x0C03
#define OP_SET_EVENT_MASK   0x0C01
#define OP_CREATE_CONN      0x0405
#define OP_DISCONNECT       0x0406
#define EVT_DISCONN_COMPLETE 0x05
#define EVT_CONN_COMPLETE   0x03
#define EVT_CMD_COMPLETE    0x0E
#define EVT_CMD_STATUS      0x0F

typedef struct {
    uint32_t magic;
    uint8_t  action;
    uint8_t  controller[6];
    uint8_t  console[6];
    char     macro[MACRO_NAME_MAX + 1];
} wake_req_t;

typedef struct {
    uint32_t magic;
    char     text[32];
} wake_result_t;

RTC_NOINIT_ATTR static wake_req_t s_req;
RTC_NOINIT_ATTR static wake_result_t s_result;

typedef struct {
    uint8_t  len;
    uint8_t  data[64];
} hci_evt_t;

static QueueHandle_t s_evt_q;

static void vhci_send_available(void) {}

static int vhci_recv(uint8_t *data, uint16_t len)
{
    if (!s_evt_q || !data || len < 3 || data[0] != 0x04) return 0;   /* HCI events only */
    hci_evt_t ev;
    ev.len = len > sizeof(ev.data) ? sizeof(ev.data) : len;
    memcpy(ev.data, data, ev.len);
    xQueueSend(s_evt_q, &ev, 0);
    return 0;
}

static const esp_vhci_host_callback_t VHCI_CB = {
    .notify_host_send_available = vhci_send_available,
    .notify_host_recv = vhci_recv,
};

static bool hci_send(const uint8_t *pkt, uint16_t len)
{
    for (int i = 0; i < VHCI_TX_POLL_MAX && !esp_vhci_host_check_send_available(); i++) {
        vTaskDelay(pdMS_TO_TICKS(VHCI_TX_POLL_MS));
    }
    if (!esp_vhci_host_check_send_available()) return false;
    esp_vhci_host_send_packet((uint8_t *)pkt, len);
    return true;
}

/* returns HCI status, or -1 on timeout */
static int hci_cmd(uint16_t opcode, const uint8_t *params, uint8_t plen, uint32_t timeout_ms)
{
    uint8_t pkt[4 + 32];
    pkt[0] = 0x01;
    pkt[1] = opcode & 0xFF;
    pkt[2] = opcode >> 8;
    pkt[3] = plen;
    if (plen) memcpy(pkt + 4, params, plen);
    if (!hci_send(pkt, 4 + plen)) return -1;
    TickType_t start = xTaskGetTickCount();
    hci_evt_t ev;
    while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(timeout_ms)) {
        if (xQueueReceive(s_evt_q, &ev, pdMS_TO_TICKS(50)) != pdTRUE) continue;
        const uint8_t *d = ev.data;
        if (d[1] == EVT_CMD_COMPLETE && ev.len >= 7 && (d[4] | (d[5] << 8)) == opcode) return d[6];
        if (d[1] == EVT_CMD_STATUS && ev.len >= 7 && (d[5] | (d[6] << 8)) == opcode) return d[3];
    }
    return -1;
}

static void controller_stop(void)
{
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
}

static const char *do_wake(const uint8_t controller[6], const uint8_t console[6])
{
    uint8_t own[6];
    esp_read_mac(own, ESP_MAC_BT);

    if (esp_iface_mac_addr_set(controller, ESP_MAC_BT) != ESP_OK) return "Spoof error";

    const char *result = "No response";
    esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    if (esp_bt_controller_init(&cfg) != ESP_OK) { result = "Init error"; goto restore; }
    if (esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT) != ESP_OK) { result = "Enable error"; goto stop; }
    if (esp_vhci_host_register_callback(&VHCI_CB) != ESP_OK) { result = "VHCI error"; goto stop; }
    vTaskDelay(pdMS_TO_TICKS(VHCI_WARMUP_MS));
    xQueueReset(s_evt_q);

    if (hci_cmd(OP_RESET, NULL, 0, 1000) != 0) { result = "Controller not ready"; goto stop; }
    static const uint8_t mask[8] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x00};
    hci_cmd(OP_SET_EVENT_MASK, mask, sizeof(mask), 1000);

    uint8_t le[6];
    for (int i = 0; i < 6; i++) le[i] = console[5 - i];
    /* HCI Create Connection (Core Spec Vol 4 Part E 7.1.5) */
    const uint8_t params[13] = {le[0], le[1], le[2], le[3], le[4], le[5],
                                HCI_BR_PACKET_TYPE & 0xFF, HCI_BR_PACKET_TYPE >> 8,
                                0x02,        /* page scan repetition mode R2 */
                                0x00,        /* reserved */
                                0x00, 0x00,  /* clock offset (invalid) */
                                0x01};       /* allow role switch */
    int st = hci_cmd(OP_CREATE_CONN, params, sizeof(params), 1000);
    if (st != 0) { result = st < 0 ? "No response" : "Rejected"; goto stop; }

    char c[18], t[18];
    bda_to_str(console, t, sizeof(t));
    bda_to_str(controller, c, sizeof(c));
    ESP_LOGI(TAG, "paging %s as %s", t, c);

    TickType_t start = xTaskGetTickCount();
    hci_evt_t ev;
    result = "No response";
    while ((xTaskGetTickCount() - start) < pdMS_TO_TICKS(PAGE_TIMEOUT_MS)) {
        if (xQueueReceive(s_evt_q, &ev, pdMS_TO_TICKS(100)) != pdTRUE) continue;
        if (ev.data[1] == EVT_CONN_COMPLETE && ev.len >= 12 && memcmp(&ev.data[6], le, 6) == 0) {
            uint8_t status = ev.data[3];
            ESP_LOGI(TAG, "connection complete, status 0x%02x", status);
            result = status == 0x00 ? "Success" : status == 0x04 ? "Page timeout" : "BT error";
            if (status == 0x00) {
                /* close the link cleanly before the controller goes down */
                const uint8_t dp[3] = {ev.data[4], ev.data[5], 0x13};   /* handle, "remote user terminated" */
                hci_cmd(OP_DISCONNECT, dp, sizeof(dp), 500);
                TickType_t t0 = xTaskGetTickCount();
                while ((xTaskGetTickCount() - t0) < pdMS_TO_TICKS(1000)) {
                    if (xQueueReceive(s_evt_q, &ev, pdMS_TO_TICKS(50)) == pdTRUE && ev.data[1] == EVT_DISCONN_COMPLETE) break;
                }
            }
            break;
        }
    }

stop:
    controller_stop();
    vTaskDelay(pdMS_TO_TICKS(100));
restore:
    esp_iface_mac_addr_set(own, ESP_MAC_BT);
    return result;
}

bool wake_request(wake_action_t action, const char *macro, char *err, size_t errlen)
{
    uint8_t controller[6], console[6];
    if (!parse_mac(g_cfg.controller_mac, controller)) {
        snprintf(err, errlen, "controller_mac not set (Settings)");
        return false;
    }
    if (g_cfg.console_mac[0]) {
        if (!parse_mac(g_cfg.console_mac, console)) { snprintf(err, errlen, "console_mac invalid"); return false; }
    } else {
        const uint8_t *host = NULL;
        if (!kb_paired(&host)) {
            snprintf(err, errlen, "console_mac not set and keyboard not paired");
            return false;
        }
        memcpy(console, host, 6);
    }
    memset(&s_req, 0, sizeof(s_req));
    s_req.magic = WAKE_MAGIC;
    s_req.action = (uint8_t)action;
    memcpy(s_req.controller, controller, 6);
    memcpy(s_req.console, console, 6);
    if (macro) strlcpy(s_req.macro, macro, sizeof(s_req.macro));
    ESP_LOGI(TAG, "wake requested (%s), restarting", action == WAKE_THEN_MACRO ? "remote start" : "wake only");
    app_set_status("waking");
    restart_later(400);
    return true;
}

bool wake_boot_handler(char *macro, size_t macro_len, bool *then_macro)
{
    *then_macro = false;
    macro[0] = 0;
    if (s_result.magic != WAKE_MAGIC) {
        s_result.magic = WAKE_MAGIC;
        s_result.text[0] = 0;
    }
    if (s_req.magic == POSTWAKE_MAGIC && esp_reset_reason() == ESP_RST_SW) {
        /* second boot after a wake: Bluetooth starts fresh with our own address */
        s_req.magic = 0;
        if (s_req.action == WAKE_THEN_MACRO) {
            *then_macro = true;
            s_req.macro[sizeof(s_req.macro) - 1] = 0;
            strlcpy(macro, s_req.macro, macro_len);
        }
        return true;
    }
    if (s_req.magic != WAKE_MAGIC || esp_reset_reason() != ESP_RST_SW) {
        s_req.magic = 0;
        if (esp_reset_reason() != ESP_RST_SW) s_result.text[0] = 0;
        return false;
    }
    wake_req_t req = s_req;
    s_req.magic = 0;               /* never run twice */

    s_evt_q = xQueueCreate(8, sizeof(hci_evt_t));
    const char *r = do_wake(req.controller, req.console);
    vQueueDelete(s_evt_q);
    s_evt_q = NULL;
    ESP_LOGI(TAG, "wake result: %s", r);
    strlcpy(s_result.text, r, sizeof(s_result.text));

    /* Restart once more instead of re-initialising the controller in this boot:
       the controller was just used with another address. */
    s_req = req;
    s_req.magic = POSTWAKE_MAGIC;
    ESP_LOGI(TAG, "restarting for a clean Bluetooth start");
    esp_restart();
    return true;
}

const char *app_last_wake(void)
{
    return s_result.magic == WAKE_MAGIC ? s_result.text : "";
}

void app_set_last_wake(const char *result)
{
    s_result.magic = WAKE_MAGIC;
    strlcpy(s_result.text, result, sizeof(s_result.text));
}
