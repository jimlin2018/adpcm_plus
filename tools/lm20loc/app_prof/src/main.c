/*
 * podmic_adpcm 0.9.0 worst-frame cycle test on the nRF54LM20 (cpuapp, Cortex-M33, 128 MHz, RRAM cache on).
 * - enables the DWT cycle counter. On the nRF54LM20 it only counts while a debugger keeps the debug domain
 *   powered (J-Link connected the whole time): it waits up to 30 s for it to run, else the report says INVALID,
 * - measures the real core clock (CYCCNT against the GRTC system counter) and checks it (128 MHz +-4 %),
 * - runs cyc_run() (src/cyc_core.c): per clip and frame 1 encode + 4 decodes, interrupts locked per call,
 *   with plausibility checks (INVALID instead of WITHIN / OVER when they fail),
 * - keeps the report in a fixed, named RAM buffer (cyc_rep: magic, status, length, text; see README, read it
 *   with JLinkExe savebin) and also prints it on the console (RTT) every 5 s.
 * No radio, BT, USB, PMIC, I2C or GPIO use.
 */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/version.h>
#include <cmsis_core.h>
#include "cyc_core.h"
#include "podmic_adpcm.h"

/* the report, readable over SWD without RTT (README: nm zephyr.elf | grep cyc_rep, JLinkExe savebin):
 * magic "CYCREPORT1\0\0", then status (0 running, 1 PASS, 2 FAIL, 3 INVALID), len, seq, then len bytes of text */
#define CYC_REP_TEXT 98304
struct cyc_report {
	char magic[12];
	volatile uint32_t status, len, seq;
	char text[CYC_REP_TEXT];
};
struct cyc_report cyc_rep;   /* .bss; magic written first thing in main() */
#define report cyc_rep.text
static size_t rlen;
static int truncated;

void cyc_print(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	int n = vsnprintf(report + rlen, sizeof(report) - rlen, fmt, ap);

	va_end(ap);
	if (n < 0 || (size_t)n >= sizeof(report) - rlen) {
		truncated = 1;
		rlen = sizeof(report) - 1;
	} else {
		rlen += (size_t)n;
	}
	cyc_rep.len = (uint32_t)rlen;
}

uint32_t cyc_now(void) { return DWT->CYCCNT; }
uint64_t cyc_wall_us(void) { return k_cycle_get_64() * 1000000ull / sys_clock_hw_cycles_per_sec(); }
unsigned cyc_irq_off(void) { return irq_lock(); }
void cyc_irq_on(unsigned key) { irq_unlock(key); }

static uint32_t core_hz(void)
{
	uint64_t s0 = k_cycle_get_64();
	uint32_t c0 = DWT->CYCCNT;

	k_busy_wait(200000);
	uint32_t c1 = DWT->CYCCNT;
	uint64_t s1 = k_cycle_get_64();
	uint64_t us = (s1 - s0) * 1000000ull / sys_clock_hw_cycles_per_sec();

	return us ? (uint32_t)((uint64_t)(c1 - c0) * 1000000ull / us) : 0;
}

static void emit(const char *p, size_t n)
{
	/* 128 B chunks, 20 ms apart: the RTT up buffer (1 KB, no-block-skip) never overflows */
	for (size_t i = 0; i < n; i += 128) {
		char tmp[129];
		size_t k = MIN(128, n - i);

		memcpy(tmp, p + i, k);
		tmp[k] = 0;
		printk("%s", tmp);
		k_busy_wait(20000);
	}
}

#define STR2(x) #x
#define STR(x) STR2(x)

extern char _SEGGER_RTT[];

int main(void)
{
	int stopped = 1, inv = 0;

	memcpy(cyc_rep.magic, "CYCREPORT1\0", 12);

	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	for (uint32_t n = 0; n < 300; n++) {   /* up to 30 s */
		uint32_t a = DWT->CYCCNT;

		k_busy_wait(1000);
		if (DWT->CYCCNT != a) {
			stopped = 0;
			break;
		}
		CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
		DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
		if (n % 20 == 0) {
			printk("CYC,wait,cyccnt_stopped,n=%u (keep a J-Link connected)\n", (unsigned)n);
		}
		k_busy_wait(99000);
	}
	k_busy_wait(500000);

	const uint32_t hz0 = core_hz();
	const uint32_t lo = CYC_HZ_NOM / 100u * (100u - CYC_HZ_TOL), hi = CYC_HZ_NOM / 100u * (100u + CYC_HZ_TOL);

	cyc_print("CYC,hdr,board=%s,soc=%s,zephyr=%s,lib=%s,frame=%d,pkt=%d,lib_opt=%s,cache_mgmt=%d,external_cache=%d\n",
		  CONFIG_BOARD, CONFIG_SOC, KERNEL_VERSION_STRING, adp_version(), ADP_FRAME_NS, ADP_PKT_BYTES,
		  STR(CYC_LIB_OPT), IS_ENABLED(CONFIG_CACHE_MANAGEMENT), IS_ENABLED(CONFIG_EXTERNAL_CACHE));
	cyc_print("CYC,addr,cyc_rep=0x%08x,size=%u,segger_rtt=0x%08x\n", (unsigned)(uintptr_t)&cyc_rep,
		  (unsigned)sizeof(cyc_rep), (unsigned)(uintptr_t)_SEGGER_RTT);
	cyc_print("CYC,clk,when=before,hz=%u\n", (unsigned)hz0);
	if (stopped) {
		inv++;
		cyc_print("CYC,invalid,reason=cyccnt_not_advancing (DWT counts only with a debugger connected)\n");
	}
	emit(report, rlen);
	int cinv = 0;
	const int bad = cyc_run(0, hz0, &cinv);
	const uint32_t hz1 = core_hz();

	inv += cinv;
	cyc_print("CYC,clk,when=after,hz=%u\n", (unsigned)hz1);
	if (hz0 < lo || hz0 > hi || hz1 < lo || hz1 > hi) {
		inv++;
		cyc_print("CYC,invalid,reason=core_clock_out_of_range,lo=%u,hi=%u\n", (unsigned)lo, (unsigned)hi);
	}
	if (truncated) {
		cyc_print("CYC,error,what=report_truncated\n");
	}
	cyc_worst(inv);
	const char *st = inv ? "INVALID" : (bad ? "FAIL" : "PASS");

	cyc_print("CYC,status,%s,crc_fail=%d,invalid=%d\n", st, bad, inv);
	cyc_rep.status = inv ? 3u : (bad ? 2u : 1u);
	for (unsigned seq = 0;; seq++) {
		cyc_rep.seq = seq;
		printk("CYC,begin,seq=%u,len=%u\n", seq, (unsigned)rlen);
		emit(report, rlen);
		printk("CYC,end,seq=%u,status=%s\n", seq, st);
		k_busy_wait(5000000);
	}
	return 0;
}
