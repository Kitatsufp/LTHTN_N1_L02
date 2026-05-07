/*
 * uart.c
 *
 * UART3 polling driver for RA6M5
 * Fixed against RA6M5 User Manual Chapter 30 (SCI Asynchronous Mode)
 *
 * Fixes applied:
 *  1. Removed duplicate SMR.CKS=0 (was overridden immediately after)
 *  2. Corrected BRR comment: BRR=80 + CKS=1 targets PCLK≈100MHz (UM Table 30.11)
 *  3. Removed all SSR_b.TDRE=0 manual clears (UM Sec 30.2.15 Note: must not clear
 *     TDRE/RDRF by SSR access during normal operation; writing TDR clears TDRE)
 *  4. Removed SSR_b.RDRF=0 manual clear (same UM Note; reading RDR clears RDRF)
 *  5. Fixed error handler: read RDR BEFORE clearing flags (UM Fig 30.21 step [6][7])
 *  6. Added read-back confirmation after clearing error flags (UM Fig 30.21 step [8])
 *  7. Added SEMR explicit init (UM Table 30.28 step 6)
 *  8. Added SCR.CKE explicit set (UM Table 30.28 step 4)
 */

#include "uart.h"

static bool last_packet_was_acked = false;

/* =========================================================
 * PHẦN 1: KHỞI TẠO
 * ========================================================= */

/*
 * Initialize UART3 (SCI3) — 9600 8N1 Polling Mode
 * Follows UM Table 30.28: SCI Init Sequence (non-FIFO, asynchronous)
 *
 * BRR Formula (UM Table 30.6, BGDM=0, ABCS=0, ABCSE=0):
 *   N = PCLK_Hz / (64 × 2^(2n-1) × B) - 1
 * With CKS=1 (n=1), B=9600:
 *   N = PCLK / (128 × 9600) - 1
 *   → PCLK = 100 MHz → N = 80 (error = 0.47%, UM Table 30.11)
 *
 * * Verify your PCLKA matches 100 MHz before use *
 */
void uart3_init(void) {
    /* --- UM Step 1: Cancel module stop for SCI3 --- */
    R_MSTP->MSTPCRB_b.MSTPB28 = 0;

    /* --- UM Step 2: Set SCR = 0x00 first (disable TE, RE, TIE, RIE, TEIE) --- */
    /* BRR can only be written when TE=0 and RE=0 (UM Sec 30.2.20) */
    R_SCI3->SCR = 0x00;

    /* --- UM Step 3: FCR.FM = 0 (non-FIFO mode) --- */
    /* Default is 0; set explicitly for clarity */
    R_SCI3->FCR_b.FM = 0;

    /* --- UM Step 4: Set SCR.CKE[1:0] (internal clock, no SCK output) --- */
    R_SCI3->SCR_b.CKE = 0;

    /* --- UM Step 5: Clear SIMR1.IICM and SPMR bits (not IIC/SPI mode) --- */
    R_SCI3->SIMR1_b.IICM = 0;
    R_SCI3->SPMR_b.CKPH   = 0;
    R_SCI3->SPMR_b.CKPOL  = 0;

    /* --- UM Step 6: Set format in SMR, SCMR, SEMR --- */
    /* SMR: CKS=1 (PCLK/4, n=1 in BRR formula), CM=0 (async), CHR=0 (8-bit),
     *      PE=0 (no parity), STOP=0 (1 stop bit), MP=0 */
    R_SCI3->SMR   = 0x01;       /* CKS[1:0]=01b, all others = 0 */
    R_SCI3->SCMR_b.SMIF  = 0;  /* Not smart card */
    R_SCI3->SCMR_b.SINV  = 0;  /* Not inverted */
    R_SCI3->SCMR_b.SDIR  = 0;  /* LSB first */
    R_SCI3->SEMR = 0x00;       /* BGDM=0, ABCS=0, ABCSE=0 — matches BRR formula */

    /* --- UM Step 8: Set BRR (TE=0, RE=0 confirmed above) --- */
    /* PCLK=100MHz, CKS=1(n=1), B=9600 → N=80, error=0.47% (UM Table 30.11) */
    R_SCI3->BRR = 80;

    /* --- UM Step 10: Configure I/O pins (after BRR, before enabling TE/RE) --- */
    /* Unlock PFS write protection */
    R_PMISC->PWPR_b.B0WI  = 0;
    R_PMISC->PWPR_b.PFSWE = 1;

    /* P707 = TXD3 */
    R_PFS->PORT[7].PIN[7].PmnPFS_b.PMR  = 0;   /* Temporarily GPIO before PSEL */
    R_PFS->PORT[7].PIN[7].PmnPFS_b.PSEL = 5;   /* SCI3 function */
    R_PFS->PORT[7].PIN[7].PmnPFS_b.PMR  = 1;   /* Switch to peripheral */

    /* P706 = RXD3 */
    R_PFS->PORT[7].PIN[6].PmnPFS_b.PMR  = 0;
    R_PFS->PORT[7].PIN[6].PmnPFS_b.PSEL = 5;   /* SCI3 function */
    R_PFS->PORT[7].PIN[6].PmnPFS_b.PMR  = 1;

    /* Lock PFS */
    R_PMISC->PWPR_b.PFSWE = 0;
    R_PMISC->PWPR_b.B0WI  = 1;

    /* --- UM Step 11: Enable TE and RE --- */
    R_SCI3->SCR_b.TE = 1;
    R_SCI3->SCR_b.RE = 1;

    /* Dummy read RDR to flush any garbage left in receive buffer */
    volatile uint8_t dummy = R_SCI3->RDR;
    (void)dummy;
}

/* =========================================================
 * PHẦN 2: GỬI GÓI TIN
 * ========================================================= */

/*
 * Internal: Send one byte, polling TDRE.
 *
 * Per UM Sec 30.2.15 Note:
 *   "RDRF and TDRE should not be cleared by SSR register access
 *    unless communication is interrupted."
 * Writing TDR automatically clears TDRE (UM TDRE clearing condition:
 *   "When SCR.TE=1 and data is written to TDR").
 * Do NOT write SSR_b.TDRE = 0 manually.
 */
static void uart3_send_byte(uint8_t data) {
    /* Wait until TDR is empty (hardware clears TDRE when TSR takes the data) */
    while (R_SCI3->SSR_b.TDRE == 0);
    /* Writing TDR automatically clears TDRE — no manual SSR write needed */
    R_SCI3->TDR = data;
}

/*
 * Send full packet: [0xAA] [payload...] [0x55]
 * Waits for TEND after the last byte to confirm the shift register is empty.
 */
void uart3_send_packet(SystemData_t *pkt) {
    const uint8_t *raw_bytes = (const uint8_t *)pkt;
    const size_t   len       = sizeof(SystemData_t);

    taskENTER_CRITICAL();

    /* 1. Start marker */
    uart3_send_byte(0xAA);

    /* 2. Payload */
    for (size_t i = 0; i < len; i++) {
        uart3_send_byte(raw_bytes[i]);
    }

    /* 3. End marker */
    uart3_send_byte(0x55);

    /* 4. Wait until shift register is fully empty (TEND = 1)
     *    TEND is set after the last stop bit has been transmitted (UM Sec 30.2.15).
     *    This guarantees the line is idle before releasing the critical section. */
    while (R_SCI3->SSR_b.TEND == 0);

    taskEXIT_CRITICAL();
}

/* =========================================================
 * PHẦN 3: CHỜ ACK
 * ========================================================= */

/*
 * Internal: Clear receive error flags following the UM flow (Fig 30.21):
 *   [6] Read RDR first (especially required for overrun error).
 *   [7] Write 0 to ORER, FER, PER flags.
 *   [8] Read back to confirm flags are cleared.
 *
 * Note on UM Table 30.30:
 *   - ORER: receive data is LOST (not in RDR). RDR still holds previous data.
 *   - FER/PER: receive data IS transferred to RDR.
 *   Reading RDR handles all three cases correctly.
 */
static void uart3_clear_errors(void) {
    /* Step [6]: Read RDR before clearing flags.
     * For ORER this is mandatory to allow next reception.
     * For FER/PER the errored data is already in RDR — discard it. */
    volatile uint8_t dummy = R_SCI3->RDR;
    (void)dummy;

    /* Step [7]: Clear error flags */
    R_SCI3->SSR_b.ORER = 0;
    R_SCI3->SSR_b.FER  = 0;
    R_SCI3->SSR_b.PER  = 0;

    /* Step [8]: Read back to confirm flags are actually cleared (UM requirement) */
    volatile uint8_t ssr_check = R_SCI3->SSR;
    (void)ssr_check;
}

/*
 * Wait for a single ACK byte ('A') within timeout_ms milliseconds.
 * Each loop iteration is approximately 1 ms via BSP software delay.
 *
 * Returns true if 'A' is received in time, false on timeout.
 */
bool uart3_wait_ack(uint32_t timeout_ms) {
    for (uint32_t i = 0; i < timeout_ms; i++) {

        /* Clear any receive errors before checking data.
         * Reception is blocked while any of ORER/FER/PER is set (UM Sec 30.3.9). */
        if (R_SCI3->SSR_b.ORER || R_SCI3->SSR_b.FER || R_SCI3->SSR_b.PER) {
            uart3_clear_errors();
        }

        /* Check if received data is available */
        if (R_SCI3->SSR_b.RDRF) {
            /* Reading RDR automatically clears RDRF (UM RDRF clearing condition:
             * "When data is forwarded from the RDR register").
             * Do NOT write SSR_b.RDRF = 0 manually (same UM Note as TDRE). */
            uint8_t val = R_SCI3->RDR;

            if (val == 'A') {
                last_packet_was_acked = true;
                return true;
            }
            /* Non-ACK byte received — discard and keep waiting */
        }

        R_BSP_SoftwareDelay(1, BSP_DELAY_UNITS_MILLISECONDS);
    }

    last_packet_was_acked = false;
    return false;
}

/* =========================================================
 * PHẦN 4: KIỂM TRA KẾT NỐI
 * ========================================================= */

bool uart3_check_connection(void) {
    return last_packet_was_acked;
}
