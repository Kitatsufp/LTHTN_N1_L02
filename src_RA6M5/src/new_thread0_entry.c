/*
 * new_thread0_entry.c
 *
 * Thread chính của hệ thống:
 *   - Khởi tạo toàn bộ phần cứng
 *   - Vòng lặp chính: đọc sensor → NN dự đoán → phân loại AQ → gửi UART → chờ ACK → LED
 *
 * Chu kỳ: 1000ms (vTaskDelayUntil đảm bảo chính xác)
 *
 * Timing ước tính mỗi iteration (worst case):
 *   rtc_get_system_data_time() : ~μs
 *   sensors_read_all()         : ~vài ms (I2C polling)
 *   nn_window_push + nn_predict: ~<1ms   (static buffer, không malloc)
 *   uart3_send_packet()        : ~60ms   (58 bytes @ 9600 baud)
 *   uart3_wait_ack()           : 0–200ms (timeout)
 *   ─────────────────────────────────────────────────────────────
 *   Tổng worst case            : ~265ms  (vTaskDelayUntil tự bù phần còn lại)
 */

#include "new_thread0.h"
#include "app_data.h"
#include "sensors.h"
#include "uart.h"
#include "led_btn.h"
#include "rtc.h"
#include "nn_inference.h"

/* FreeRTOS */
#include "FreeRTOS.h"
#include "task.h"

/* ─────────────────────────────────────────────────────────────
 * CONFIGURATION
 * ───────────────────────────────────────────────────────────── */

#define MAIN_LOOP_PERIOD_MS     1000U
#define ACK_TIMEOUT_MS          200U

#define RTC_INIT_YEAR           2026U
#define RTC_INIT_MONTH          5U
#define RTC_INIT_DAY            4U
#define RTC_INIT_HOUR           12U
#define RTC_INIT_MINUTE         37U
#define RTC_INIT_SECOND         30U

#define LED_COLOR_GREEN         2
#define LED_COLOR_RED           3


#define IAQ_THRESHOLD_VERY_GOOD     1.9f   /* ≤ 1.9 → AQ_VERY_GOOD */
#define IAQ_THRESHOLD_GOOD          2.9f   /* ≤ 2.9 → AQ_GOOD      */
#define IAQ_THRESHOLD_MEDIUM        3.9f   /* ≤ 3.9 → AQ_MEDIUM    */
#define IAQ_THRESHOLD_POOR          4.9f   /* ≤ 4.9 → AQ_POOR      */
                                           /* > 4.9 → AQ_BAD        */

static AirQuality_t classify_air_quality(const nn_prediction_t *pred)
{
    float iaq = pred->iaq_filt;   /* IAQ predicted, range 1.0–5.0 */

    /* Sentinel: window chưa đủ mẫu hoặc vẫn đang warmup */
    if (iaq < 0.0f)                          return AQ_UNKNOWN;

    /* Mức 1 — Rất tốt : IAQ ≤ 1.9 */
    if (iaq <= IAQ_THRESHOLD_VERY_GOOD)      return AQ_VERY_GOOD;

    /* Mức 2 — Tốt     : 2.0 ≤ IAQ ≤ 2.9 */
    if (iaq <= IAQ_THRESHOLD_GOOD)           return AQ_GOOD;

    /* Mức 3 — Trung bình : 3.0 ≤ IAQ ≤ 3.9 */
    if (iaq <= IAQ_THRESHOLD_MEDIUM)         return AQ_MEDIUM;

    /* Mức 4 — Kém     : 4.0 ≤ IAQ ≤ 4.9 */
    if (iaq <= IAQ_THRESHOLD_POOR)           return AQ_POOR;

    /* Mức 5 — Rất tệ  : IAQ ≥ 5.0 */
    return AQ_BAD;
}

/* ─────────────────────────────────────────────────────────────
 * THREAD ENTRY
 * ───────────────────────────────────────────────────────────── */

void new_thread0_entry(void *pvParameters)
{
    FSP_PARAMETER_NOT_USED(pvParameters);

    /* ── 1. Khởi tạo giao diện (LED & Button) ── */
    ui_init();

    /* ── 2. Khởi tạo UART3 (9600 baud, TX: P707, RX: P706) ── */
    uart3_init();

    /* ── 3. Khởi tạo RTC ── */
    rtc_init_hardware(RTC_INIT_YEAR,
                      RTC_INIT_MONTH,
                      RTC_INIT_DAY,
                      RTC_INIT_HOUR,
                      RTC_INIT_MINUTE,
                      RTC_INIT_SECOND);

    /*
     * ── 4. Khởi tạo cảm biến ──
     *
     * sensors_init() đảm nhiệm:
     *   - I2C bus recovery + init
     *   - sensor_filter_init()    ← filter Median + EMA
     *   - zmod4410_init_system()  ← ZMOD4410 hardware + algorithm
     */
    sensors_init();

    /* ── 5. Khởi tạo NN inference module ── */
    nn_inference_init();

    /* ── Biến vòng lặp ── */
    SystemData_t sensor_data;
    TickType_t   xLastWakeTime;
    const TickType_t xFrequency = pdMS_TO_TICKS(MAIN_LOOP_PERIOD_MS);

    /*
     * Khởi tạo sentinel cho tất cả các trường dự đoán.
     * Python parser nhận -1.0f / AQ_UNKNOWN khi window NN chưa đủ mẫu.
     */
    sensor_data.iaq_pred    = -1.0f;
    sensor_data.tvoc_pred   = -1.0f;
    sensor_data.eco2_pred   = -1.0f;
    sensor_data.etoh_pred   = -1.0f;
    sensor_data.air_quality = (uint8_t)AQ_UNKNOWN;

    xLastWakeTime = xTaskGetTickCount();

    /* ─────────────────────────────────────────────────────────
     * VÒNG LẶP CHÍNH
     * ───────────────────────────────────────────────────────── */
    while (1)
    {
        /* ── 6. Đợi đúng chu kỳ 1000ms ── */
        vTaskDelayUntil(&xLastWakeTime, xFrequency);

        /* ── 7. Đọc thời gian thực từ RTC ── */
        rtc_get_system_data_time(&sensor_data);

        /*
         * ── 8. Đọc dữ liệu cảm biến ZMOD4410 ──
         *
         * sensors_read_all() thực hiện:
         *   a. Gọi zmod4410_loop_task()           → tiến state machine ZMOD
         *   b. Gọi zmod4410_get_current_results()  → lấy kết quả raw
         *   c. Nếu new_data_available:
         *        sensor_data.*_raw  = raw từ ZMOD
         *        sensor_data.*_filt = qua Median + EMA
         *   d. Nếu !new_data_available:
         *        sensor_data.*_raw  = -1.0f (sentinel)
         *        sensor_data.*_filt = last EMA (hoặc -1.0f nếu warmup thật)
         */
        sensors_read_all(&sensor_data);

        /*
         * ── 9. NN Prediction & Air Quality Classification ──
         *
         * a. nn_window_push(): đẩy filt values vào sliding window.
         *    Trả false nếu có giá trị âm (warmup sentinel) → skip.
         *
         * b. nn_window_ready(): kiểm tra đủ NN_WINDOW mẫu hợp lệ.
         *    Chưa đủ → giữ sentinel, bỏ qua predict.
         *
         * c. nn_predict(): forward pass MLP (40→64→32→4).
         *    NN_OK        → ghi pred fields + phân loại air_quality
         *    NN_ERR_WARMUP → warmup sentinel lọt vào window, giữ cũ.
         */
        if (nn_window_push(sensor_data.iaq_filt,
                           sensor_data.tvoc_filt,
                           sensor_data.eco2_filt,
                           sensor_data.etoh_filt))
        {
            if (nn_window_ready())
            {
                nn_prediction_t nn_out;
                nn_status_t     nn_status = nn_predict(&nn_out);

                if (nn_status == NN_OK)
                {
                    sensor_data.iaq_pred    = nn_out.iaq_filt;
                    sensor_data.tvoc_pred   = nn_out.tvoc_filt;
                    sensor_data.eco2_pred   = nn_out.eco2_filt;
                    sensor_data.etoh_pred   = nn_out.etoh_filt;

                    /*
                     * Phân loại theo 5 mức UBA/ZMOD4410:
                     *   1=VERY_GOOD  2=GOOD  3=MEDIUM  4=POOR  5=BAD
                     */
                    sensor_data.air_quality =
                        (uint8_t)classify_air_quality(&nn_out);
                }
                /*
                 * NN_ERR_WARMUP: giữ nguyên pred fields và air_quality
                 * từ lần predict thành công gần nhất (hoặc sentinel init).
                 */
            }
        }


        uart3_send_packet(&sensor_data);

        /* ── 11. Chờ ACK từ Python (timeout 200ms) ── */
        bool is_acked = uart3_wait_ack(ACK_TIMEOUT_MS);

        /* ── 12. Cập nhật LED kết nối ── */
        led_set_color(is_acked ? LED_COLOR_GREEN : LED_COLOR_RED);
    }
}
