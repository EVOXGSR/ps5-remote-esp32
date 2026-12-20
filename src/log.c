/* In-memory log for the web UI.
 *
 * Every ESP_LOG line is also written to a ring buffer. The buffer lives in
 * .noinit RAM, so it survives software restarts - including the restart that
 * a wake does - and the web UI can show what happened before and after it.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "esp_private/panic_internal.h"
#include "esp_debug_helpers.h"
#include "esp_cpu_utils.h"
#include "xtensa_context.h"

#include "app.h"

#define LOG_SIZE   8192
#define LOG_MAGIC  0x4C4F4731u   /* "LOG1" */

typedef struct {
    uint32_t magic;
    uint32_t head;               /* total bytes ever written (wraps at 4 GB) */
    uint32_t check;              /* magic ^ head, guards against garbage after power-on */
    char buf[LOG_SIZE];
} log_ring_t;

static __NOINIT_ATTR log_ring_t s_ring;

/* Crash record: filled by the panic handler wrapper, printed on the next boot.
   Decode the addresses with: xtensa-esp32-elf-addr2line -pfiaC -e ps5_remote.elf <pc> ... */
#define CRASH_MAGIC 0x43525348u
#define CRASH_BT    10
typedef struct {
    uint32_t magic;
    const char *reason;
    uint32_t exccause, excvaddr, core;
    uint32_t bt[CRASH_BT];
    uint32_t n;
} crash_t;
static __NOINIT_ATTR crash_t s_crash;

void __real_esp_panic_handler(panic_info_t *info);
void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    s_crash.magic = 0;
    s_crash.reason = info->reason;
    s_crash.core = (uint32_t)info->core;
    s_crash.n = 0;
    const XtExcFrame *f = (const XtExcFrame *)info->frame;
    if (f) {
        s_crash.exccause = f->exccause;
        s_crash.excvaddr = f->excvaddr;
        esp_backtrace_frame_t fr = {.pc = f->pc, .sp = f->a1, .next_pc = f->a0, .exc_frame = f};
        s_crash.bt[s_crash.n++] = esp_cpu_process_stack_pc(fr.pc);
        while (s_crash.n < CRASH_BT && fr.next_pc && esp_backtrace_get_next_frame(&fr)) {
            s_crash.bt[s_crash.n++] = esp_cpu_process_stack_pc(fr.pc);
        }
    }
    s_crash.magic = CRASH_MAGIC;
    __real_esp_panic_handler(info);
}
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_orig;
static uint32_t s_base;           /* "clear" position (not kept across restarts) */

static void ring_write(const char *s, size_t n)
{
    portENTER_CRITICAL_SAFE(&s_mux);
    for (size_t i = 0; i < n; i++) {
        s_ring.buf[s_ring.head % LOG_SIZE] = s[i];
        s_ring.head++;
    }
    s_ring.check = s_ring.magic ^ s_ring.head;
    portEXIT_CRITICAL_SAFE(&s_mux);
}

static int log_vprintf(const char *fmt, va_list ap)
{
    /* runs on the caller's stack (also small system tasks): keep it lean */
    va_list copy;
    va_copy(copy, ap);
    char line[160];
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (n > 0) {
        size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
        size_t o = 0;
        for (size_t i = 0; i < len; i++) {          /* drop ANSI colour sequences in place */
            if (line[i] == 0x1b) {
                while (i < len && line[i] != 'm') i++;
                continue;
            }
            line[o++] = line[i];
        }
        if (o && line[o - 1] != '\n' && (size_t)n >= sizeof(line)) line[o - 1] = '\n';
        ring_write(line, o);
    }
    return s_orig ? s_orig(fmt, ap) : vprintf(fmt, ap);
}

static const char *reset_str(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON: return "power on";
    case ESP_RST_SW: return "software restart";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT: return "interrupt watchdog";
    case ESP_RST_TASK_WDT: return "task watchdog";
    case ESP_RST_WDT: return "watchdog (RTC/other)";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    default: return "other";
    }
}

void log_init(void)
{
    esp_reset_reason_t r = esp_reset_reason();
    bool keep = s_ring.magic == LOG_MAGIC && s_ring.check == (LOG_MAGIC ^ s_ring.head) &&
                (r == ESP_RST_SW || r == ESP_RST_PANIC || r == ESP_RST_INT_WDT ||
                 r == ESP_RST_TASK_WDT || r == ESP_RST_WDT);
    if (!keep) {
        memset(&s_ring, 0, sizeof(s_ring));
        s_ring.magic = LOG_MAGIC;
        s_ring.check = LOG_MAGIC;
    }
    char hdr[80];
    int n = snprintf(hdr, sizeof(hdr), "----- boot: " FW_NAME " " FW_VERSION ", reset reason: %s -----\n", reset_str(r));
    ring_write(hdr, (size_t)n);
    if (keep && s_crash.magic == CRASH_MAGIC && s_crash.n <= CRASH_BT) {
        char l[200];
        int o = snprintf(l, sizeof(l), "E crash on core %u: %s (exccause %u, addr 0x%08x)\nE backtrace:",
                         (unsigned)s_crash.core, s_crash.reason ? s_crash.reason : "?",
                         (unsigned)s_crash.exccause, (unsigned)s_crash.excvaddr);
        for (uint32_t i = 0; i < s_crash.n && o < (int)sizeof(l) - 12; i++) o += snprintf(l + o, sizeof(l) - o, " 0x%08x", (unsigned)s_crash.bt[i]);
        if (o < (int)sizeof(l) - 1) l[o++] = '\n';
        ring_write(l, (size_t)o);
    }
    s_crash.magic = 0;
    s_orig = esp_log_set_vprintf(log_vprintf);
}

/* Copy log text written after position `since` into out. Returns the number of
   bytes copied; *next is the position to ask for next time. */
size_t log_read(uint32_t since, char *out, size_t outlen, uint32_t *next)
{
    portENTER_CRITICAL(&s_mux);
    uint32_t head = s_ring.head;
    uint32_t oldest = head > LOG_SIZE ? head - LOG_SIZE : 0;
    if (s_base > oldest && s_base <= head) oldest = s_base;
    if (since > head || since < oldest) since = oldest;
    size_t n = head - since;
    if (n > outlen) { since = head - (uint32_t)outlen; n = outlen; }
    for (size_t i = 0; i < n; i++) out[i] = s_ring.buf[(since + i) % LOG_SIZE];
    portEXIT_CRITICAL(&s_mux);
    *next = head;
    return n;
}

void log_clear(void)
{
    portENTER_CRITICAL(&s_mux);
    s_base = s_ring.head;
    portEXIT_CRITICAL(&s_mux);
}
