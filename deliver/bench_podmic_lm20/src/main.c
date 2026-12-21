/*
 * podmic_adpcm benchmark + bit-exact check, Zephyr target (Cortex-M33: nRF54LM20 DK cpuapp; the same
 * source also runs on the nRF54H20 DK).
 *
 * - on the nRF54H20 only: asks the cpuapp HSFLL for 320 MHz (DVFS); elsewhere the boot clock is used,
 * - measures the real core clock (DWT CYCCNT against the system timer),
 * - runs pbench_run() (cycles per frame and per stage + bit-exact checks vs the PC vectors),
 * - keeps the report in RAM and prints it on the console (UART, or RTT with rtt.conf) every 5 s,
 *   so a late terminal still sees it.
 *
 * No radio, no BT, no PMIC/I2C/GPIO use.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/version.h>
#include <cmsis_core.h>
#if defined(CONFIG_CLOCK_CONTROL_NRF_IRON_HSFLL_LOCAL) || defined(CONFIG_CLOCK_CONTROL_NRF_HSFLL_LOCAL)
#include <zephyr/drivers/clock_control/nrf_clock_control.h>
#define HAVE_DVFS 1
#endif
int pbench_run(void);

static char report[49152];
static size_t rlen;
static int truncated;

void bp_print(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(report + rlen, sizeof(report) - rlen, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= sizeof(report) - rlen) {
        truncated = 1;
        rlen = sizeof(report) - 1;
    } else {
        rlen += n;
    }
}

void bp_mark(const char *what, const char *var) { printk("BENCH,mark,%s,%s\n", what, var); }

unsigned bp_irq_off(void) { return irq_lock(); }
void bp_irq_on(unsigned key) { irq_unlock(key); }

/* DVFS request in its own thread: if the IronSide / timer interrupts are not
 * routed on this board (foreign UICR/PERIPHCONF), the request may never
 * return; main() then goes on at the boot clock. main() itself only busy-waits
 * (no interrupt needed) so the benchmark and the report do not depend on it.
 */
static volatile int dvfs_rc = -3000;   /* -3000: still pending */
static volatile int dvfs_done;

static void dvfs_thread(void *a, void *b, void *c)
{
    ARG_UNUSED(a);
    ARG_UNUSED(b);
    ARG_UNUSED(c);
#ifdef HAVE_DVFS
    const struct device *hsfll = DEVICE_DT_GET(DT_CLOCKS_CTLR(DT_NODELABEL(cpu)));
    struct nrf_clock_spec spec = {.frequency = MHZ(320)};
    dvfs_rc = device_is_ready(hsfll) ? nrf_clock_control_request_sync(hsfll, &spec, K_MSEC(2000)) : -1000;
#else
    dvfs_rc = -2000;
#endif
    dvfs_done = 1;
}

K_THREAD_STACK_DEFINE(dvfs_stack, 2048);
static struct k_thread dvfs_th;

static uint32_t core_hz(uint32_t *cyc, uint32_t *us_out)
{
    /* CYCCNT over ~200 ms of the GRTC system counter (polled, no interrupt) */
    uint64_t s0 = k_cycle_get_64();
    uint32_t c0 = DWT->CYCCNT;
    k_busy_wait(200000);
    uint32_t c1 = DWT->CYCCNT;
    uint64_t s1 = k_cycle_get_64();
    uint64_t us = (s1 - s0) * 1000000ull / sys_clock_hw_cycles_per_sec();
    *cyc = c1 - c0;
    *us_out = (uint32_t)us;
    return us ? (uint32_t)((uint64_t)(c1 - c0) * 1000000ull / us) : 0;
}

static void emit(const char *p, size_t n)
{
    /* 128 B chunks, 20 ms apart (busy wait): an RTT up buffer of 1 KB skips when full */
    for (size_t i = 0; i < n; i += 128) {
        char tmp[129];
        size_t k = MIN(128, n - i);
        memcpy(tmp, p + i, k);
        tmp[k] = 0;
        printk("%s", tmp);
        k_busy_wait(20000);
    }
}

int main(void)
{
    uint32_t cyc, us, hz0, hz1, hz2;

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    /* v2: on the nRF54H20 DK the DWT cycle counter only runs once a debugger has
     * attached (v1 measured 0 cycles until the RTT session connected). Wait until
     * CYCCNT really advances before measuring; re-arm it every 100 ms. */
    for (uint32_t n = 0;; n++) {
        uint32_t a = DWT->CYCCNT;
        k_busy_wait(1000);
        if (DWT->CYCCNT != a) {
            break;
        }
        CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
        DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
        if (n % 2000 == 0) {
            printk("BENCH,wait,cyccnt_stopped,n=%u\n", (unsigned)n);
        }
        k_busy_wait(99000);
    }
    k_busy_wait(500000); /* let the terminal settle before the timed run */

    hz0 = core_hz(&cyc, &us);
    k_thread_create(&dvfs_th, dvfs_stack, K_THREAD_STACK_SIZEOF(dvfs_stack), dvfs_thread, NULL, NULL, NULL,
                    K_PRIO_PREEMPT(CONFIG_MAIN_THREAD_PRIORITY), 0, K_NO_WAIT);
    for (int i = 0; i < 300 && !dvfs_done; i++) {
        k_busy_wait(10000);
        k_yield();
    }
    hz1 = core_hz(&cyc, &us);

    bp_print("BENCH,hdr,board=%s,soc=%s,dvfs320_rc=%d,dvfs_done=%d,zephyr=%s\n", CONFIG_BOARD, CONFIG_SOC,
             dvfs_rc, dvfs_done, KERNEL_VERSION_STRING);
    bp_print("BENCH,clk,when=boot,hz=%u\n", (unsigned)hz0);
    bp_print("BENCH,clk,when=before,cyc=%u,us=%u,hz=%u\n", (unsigned)cyc, (unsigned)us, (unsigned)hz1);
    emit(report, rlen);

    int bad = pbench_run();
    hz2 = core_hz(&cyc, &us);
    bp_print("BENCH,clk,when=after,cyc=%u,us=%u,hz=%u\n", (unsigned)cyc, (unsigned)us, (unsigned)hz2);
    if (truncated) {
        bp_print("BENCH,error,what=report_truncated\n");
    }
    for (unsigned seq = 0;; seq++) {
        printk("BENCH,begin,seq=%u,len=%u\n", seq, (unsigned)rlen);
        emit(report, rlen);
        printk("BENCH,end,seq=%u,status=%s\n", seq, bad ? "FAIL" : "PASS");
        k_busy_wait(5000000);
    }
    return 0;
}
