/*
 * rtc.c — Revised against RA6M5 User's Manual Rev.1.10 Section 23
 *
 * Bugs fixed vs original:
 *  [BUG-1] RCR2.HR24 was never set (reset value = x/undefined).
 *          Any hour ≥ 12 written while HR24=0 causes incorrect RTC
 *          operation (UM 23.2.4, 23.2.23).
 *  [BUG-2] rtc_get_system_data_time() read registers sequentially with
 *          no carry protection.  A carry mid-read produces a corrupt
 *          timestamp (UM 23.3.5, Figure 23.6).
 *
 * Issues fixed vs original:
 *  [ISS-3] Initialization sequence did not follow Figure 23.3 exactly:
 *           - Sub-clock block was dead code (RCKSEL=1 → LOCO, not sub-clock)
 *             and wasted 1 second of R_BSP_SoftwareDelay.
 *           - Missing explicit 6-count-source-cycle wait after RCKSEL write
 *             (UM Figure 23.3 step 2).
 *  [ISS-4] Written values to RCR4, RFRL, HR24, and all counter registers
 *          are reflected only after 4 read operations (UM 23.6.5).
 *          Original code did none of these confirmation reads.
 *  [ISS-6] R_BSP_SoftwareDelay(1s) called twice inside a FreeRTOS task,
 *          blocking the CPU entirely.  Replaced with vTaskDelay().
 */

#include "rtc.h"
#include "hal_data.h"

/* FreeRTOS — needed for vTaskDelay / xTaskGetSchedulerState */
#include "FreeRTOS.h"
#include "task.h"

/* =========================================================================
 * BCD helpers
 * ========================================================================= */

static uint8_t dec_to_bcd(uint8_t val)
{
    return (uint8_t)((val / 10u * 16u) + (val % 10u));
}

static uint8_t bcd_to_dec(uint8_t val)
{
    return (uint8_t)((val / 16u * 10u) + (val & 0x0Fu));
}

/* =========================================================================
 * UM 23.6.5  — Mandatory 4-read confirmation after every register write
 *
 * "The value written to the count registers, alarm registers, year alarm
 *  enable register, bits RCR2.AADJE, AADJP, and HR24, RCR4 register, or
 *  frequency register is reflected when fourth read operations are performed
 *  after writing."
 *
 * Use RTC_WAIT_REFLECT_U8  for 8-bit RTC registers.
 * Use RTC_WAIT_REFLECT_U16 for 16-bit RTC registers (RYRCNT, RFRL).
 * ========================================================================= */
#define RTC_WAIT_REFLECT_U8(reg)                    \
    do {                                            \
        volatile uint8_t _r;                        \
        _r = (reg); _r = (reg); _r = (reg); _r = (reg); \
        (void)_r;                                   \
    } while (0)

#define RTC_WAIT_REFLECT_U16(reg)                   \
    do {                                            \
        volatile uint16_t _r;                       \
        _r = (reg); _r = (reg); _r = (reg); _r = (reg); \
        (void)_r;                                   \
    } while (0)

/* =========================================================================
 * Delay helper
 *
 * Uses vTaskDelay() when the RTOS scheduler is running (normal case —
 * rtc_init_hardware is called from new_thread0_entry which is a task).
 * Falls back to R_BSP_SoftwareDelay() if called before scheduler start.
 * ========================================================================= */
static void rtc_delay_ms(uint32_t ms)
{
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED)
    {
        vTaskDelay(pdMS_TO_TICKS(ms));
    }
    else
    {
        R_BSP_SoftwareDelay(ms, BSP_DELAY_UNITS_MILLISECONDS);
    }
}

/* =========================================================================
 * rtc_init_hardware
 *
 * Implements UM Figure 23.3 (clock / count-mode setup)
 *           + UM Figure 23.4 (time register setup)
 * for the LOCO-as-count-source path (RCR4.RCKSEL = 1).
 *
 * Detailed step-by-step mapping to UM Figure 23.3:
 *   1.  RCR4.RCKSEL = 1          → "Select the count source"
 *   2.  4-read confirmation       → UM 23.6.5
 *   3.  1 ms wait                 → "Supply 6 clocks of the count source"
 *                                    (6 × 1/32768 s ≈ 183 µs; 1 ms >> this)
 *   4.  START = 0, wait           → "Set the START bit to 0"
 *   5.  RFRH = 0, RFRL = 0x00FF  → "Set frequency register" (LOCO branch)
 *       4-read confirmation       → UM 23.6.5
 *   6.  CNTMD = 0, wait           → "Select count mode"
 *   7.  RESET = 1, wait           → "Execute RTC software reset"
 *
 * Then UM Figure 23.4 (time setting):
 *   8.  HR24 = 1, 4-read confirm  → [BUG-1 fix] must be set while START=0
 *   9.  Write all counter regs    → each followed by 4-read confirmation
 *   10. START = 1, wait           → "Set the START bit to 1"
 * ========================================================================= */
void rtc_init_hardware(uint16_t y, uint8_t mon, uint8_t d,
                       uint8_t h, uint8_t m, uint8_t s)
{
    /* ── Step 0: Unlock system register write protection ─────────────────── */
    R_SYSTEM->PRCR = (uint16_t)0xA50B;

    /* ── Step 1: Ensure LOCO is running ──────────────────────────────────── */
    /* LOCO is the chosen count source (RCR4.RCKSEL = 1).                    */
    /* [ISS-3 fix] Removed the sub-clock block that was dead code.            */
    if (R_SYSTEM->LOCOCR_b.LCSTP == 1)   /* 1 = stopped */
    {
        R_SYSTEM->LOCOCR_b.LCSTP = 0;    /* Start LOCO */
        rtc_delay_ms(1);                  /* Wait for stabilization           */
    }

    /* ── Step 2: Select LOCO as count source (UM Figure 23.3, Step 1) ───── */
    R_RTC->RCR4_b.RCKSEL = 1;            /* 1 = LOCO                         */
    RTC_WAIT_REFLECT_U8(R_RTC->RCR4);    /* [ISS-4 fix] mandatory 4-read (UM 23.6.5) */

    /* ── Step 3: Wait 6 count-source cycles (UM Figure 23.3, Step 2) ────── */
    /* [ISS-3 fix] LOCO ≈ 32.768 kHz → 6 cycles ≈ 183 µs → 1 ms is safe.   */
    rtc_delay_ms(1);

    /* ── Step 4: Stop RTC counting (UM Figure 23.3, Step 3) ─────────────── */
    R_RTC->RCR2_b.START = 0;
    while (R_RTC->RCR2_b.START != 0);    /* UM: "check that the bit is updated before proceeding" */

    /* ── Step 5: Set Frequency Register for LOCO (UM Figure 23.3, LOCO) ─── */
    /* RFC = LOCO_freq / 128 − 1 = 32768 / 128 − 1 = 255 = 0x00FF            */
    /* UM 23.2.26: "Before writing to RFC[15:0] after a cold start,           */
    /*              write 0x0000 to the RFRH register."                       */
    R_RTC->RFRH = 0x0000;
    R_RTC->RFRL = 0x00FF;
    RTC_WAIT_REFLECT_U16(R_RTC->RFRL);   /* [ISS-4 fix] mandatory 4-read (UM 23.6.5) */

    /* ── Step 6: Select calendar count mode (UM Figure 23.3) ─────────────── */
    R_RTC->RCR2_b.CNTMD = 0;             /* 0 = Calendar count mode           */
    while (R_RTC->RCR2_b.CNTMD != 0);   /* Wait for hardware confirmation     */

    /* ── Step 7: RTC software reset (UM Figure 23.3 + 23.4) ─────────────── */
    /* Clears all counter/alarm registers. RESET bit self-clears when done.   */
    R_RTC->RCR2_b.RESET = 1;
    while (R_RTC->RCR2_b.RESET != 0);   /* UM: "check that the bit is 0 before proceeding" */

    /* ── Step 8: [BUG-1 FIX] Set 24-hour mode ───────────────────────────── */
    /* UM 23.2.23 (RCR2.HR24): reset value is x (UNDEFINED).                 */
    /* UM 23.2.4  (RHRCNT): "When HR24=0: from 00 to 11. When HR24=1:        */
    /*   from 00 to 23. If a value outside of this range is specified, the    */
    /*   RTC does not operate correctly."                                     */
    /* Must be changed while START=0 (UM 23.6.1).                            */
    /* [ISS-4 fix] HR24 requires 4-read confirmation (UM 23.6.5).            */
    R_RTC->RCR2_b.HR24 = 1;
    RTC_WAIT_REFLECT_U8(R_RTC->RCR2);

    /* ── Step 9: Write time registers (UM Figure 23.4) ──────────────────── */
    /* UM 23.6.1: must be written while START=0 (already stopped).           */
    /* [ISS-4 fix] Each count register requires 4-read confirmation (UM 23.6.5). */

    /* Year: RYRCNT stores 2-digit BCD (00-99); y % 100 handles 4-digit year */
    R_RTC->RYRCNT  = (uint16_t)dec_to_bcd((uint8_t)(y % 100u));
    RTC_WAIT_REFLECT_U16(R_RTC->RYRCNT);

    /* Month: BCD 01-12 */
    R_RTC->RMONCNT = dec_to_bcd(mon);
    RTC_WAIT_REFLECT_U8(R_RTC->RMONCNT);

    /* Day: BCD 01-31 */
    R_RTC->RDAYCNT = dec_to_bcd(d);
    RTC_WAIT_REFLECT_U8(R_RTC->RDAYCNT);

    /* Day-of-week: 0=Sunday (UM 23.2.5). Valid range 0-6.                   */
    /* Application does not use day-of-week; hardcoded to 0 (Sunday).        */
    R_RTC->RWKCNT  = 0U;
    RTC_WAIT_REFLECT_U8(R_RTC->RWKCNT);

    /* Hour: BCD 00-23 (valid because HR24=1 was confirmed above).           */
    /* UM 23.2.4: "PM bit is only enabled when HR24=0. Otherwise, the        */
    /*   setting in the PM bit has no effect." — PM bit safely ignored.      */
    R_RTC->RHRCNT  = dec_to_bcd(h);
    RTC_WAIT_REFLECT_U8(R_RTC->RHRCNT);

    /* Minute: BCD 00-59 */
    R_RTC->RMINCNT = dec_to_bcd(m);
    RTC_WAIT_REFLECT_U8(R_RTC->RMINCNT);

    /* Second: BCD 00-59 */
    R_RTC->RSECCNT = dec_to_bcd(s);
    RTC_WAIT_REFLECT_U8(R_RTC->RSECCNT);

    /* ── Step 10: Start RTC (UM Figure 23.4) ────────────────────────────── */
    R_RTC->RCR2_b.START = 1;
    while (R_RTC->RCR2_b.START == 0);   /* Wait for hardware confirmation     */

    /* ── Step 11: Lock system registers ─────────────────────────────────── */
    R_SYSTEM->PRCR = (uint16_t)0xA500;
}

/* =========================================================================
 * rtc_get_system_data_time
 *
 * [BUG-2 FIX] Carry-safe read per UM Section 23.3.5 / Figure 23.6.
 *
 * UM: "If a carry occurs while the 64-Hz counter and time are read,
 *      the correct time is not obtained, therefore they must be read again."
 *
 * UM Figure 23.6 Method (a) requires knowing the RTC_CUP interrupt vector
 * index in the ICU IELSR array, which is FSP-project-specific and not
 * available here.
 *
 * Equivalent safe implementation (double-second guard):
 *   1. Read RSECCNT  → sec_before    (snapshot guard start)
 *   2. Read RYRCNT, RMONCNT, RDAYCNT, RHRCNT, RMINCNT
 *   3. Read RSECCNT  → sec_after     (snapshot guard end)
 *   4. If sec_before ≠ sec_after, a carry occurred mid-read → retry.
 *
 * Correctness argument:
 *   A carry (second rollover) causes sec_after ≠ sec_before, detecting
 *   the inconsistency for every possible interleaving.  The one-second
 *   boundary cannot be crossed twice within a single loop body because
 *   reading all registers takes <<1 ms.
 * ========================================================================= */
void rtc_get_system_data_time(SystemData_t *data_ptr)
{
    uint8_t  sec_before, sec_after;
    uint8_t  min_raw, hr_raw, day_raw, mon_raw;
    uint16_t yr_raw;

    do
    {
        /* Snapshot guard start: read seconds FIRST */
        sec_before = (uint8_t)R_RTC->RSECCNT;

        /* Read all other time registers */
        yr_raw  = R_RTC->RYRCNT;
        mon_raw = (uint8_t)R_RTC->RMONCNT;
        day_raw = (uint8_t)R_RTC->RDAYCNT;
        hr_raw  = (uint8_t)R_RTC->RHRCNT;
        min_raw = (uint8_t)R_RTC->RMINCNT;

        /* Snapshot guard end: read seconds LAST */
        sec_after = (uint8_t)R_RTC->RSECCNT;

    } while (sec_before != sec_after);   /* Retry if carry happened mid-read */

    /* Convert BCD to decimal and populate output struct */

    /* RYRCNT: lower 8 bits = 2-digit BCD year (00-99) per UM 23.2.9        */
    data_ptr->year   = (uint16_t)(bcd_to_dec((uint8_t)(yr_raw & 0x00FFu)) + 2000u);

    data_ptr->month  = bcd_to_dec(mon_raw);
    data_ptr->day    = bcd_to_dec(day_raw);

    /* Mask bit 7 (undefined) and bit 6 (PM, only active when HR24=0).      */
    /* In 24-hour mode the PM bit is always 0, but masking is defensive.    */
    data_ptr->hour   = bcd_to_dec((uint8_t)(hr_raw & 0x3Fu));

    data_ptr->minute = bcd_to_dec(min_raw);
    data_ptr->second = bcd_to_dec(sec_after);
}
