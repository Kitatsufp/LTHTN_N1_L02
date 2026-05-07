/*
 * app_data.h
 *
 * Cấu trúc dữ liệu dùng chung toàn hệ thống.
 *
 * Thay đổi so với phiên bản gốc:
 *   [CẬP NHẬT] SystemData_t mở rộng thêm raw/filt/pred fields + air_quality
 *   [THÊM]     AirQuality_t enum — 5 mức UBA/ZMOD4410 + AQ_UNKNOWN
 */

#ifndef APP_DATA_H_
#define APP_DATA_H_

#include <stdint.h>
#include <stdbool.h>

/* ─────────────────────────────────────────────────────────────
 * PROTOCOL FRAMING
 * ───────────────────────────────────────────────────────────── */
#define PROTOCOL_START_BYTE  0xAA
#define PROTOCOL_END_BYTE    0x55

/* ─────────────────────────────────────────────────────────────
 * SYSTEM STATES
 * ───────────────────────────────────────────────────────────── */
typedef enum {
    STATE_INIT = 0,
    STATE_CONNECTING,
    STATE_STREAMING,
    STATE_BUFFERING,
    STATE_RETRANSMIT,
    STATE_ERROR
} SystemState_t;

/* ─────────────────────────────────────────────────────────────
 * AIR QUALITY INDEX — 5 MỨC THEO UBA / ZMOD4410 IAQ 2nd Gen
 *
 * Nguồn: Cục Môi trường Liên bang Đức (UBA) phân loại IAQ index
 *        của Renesas ZMOD4410 IAQ 2nd Generation algorithm.
 *
 * Dải IAQ      Mức   Tên                 Ý nghĩa
 * ─────────────────────────────────────────────────────────────
 *  < 0          0    UNKNOWN    Warmup / window chưa đủ mẫu
 *  ≤ 1.9        1    VERY_GOOD  Không khí sạch, mức mục tiêu lý tưởng
 *  2.0 – 2.9    2    GOOD       Tốt, an toàn cho sức khỏe
 *  3.0 – 3.9    3    MEDIUM     Trung bình, không khuyến cáo > 12 tháng
 *  4.0 – 4.9    4    POOR       Kém, không khuyến cáo > 1 tháng
 *  ≥ 5.0        5    BAD        Rất tệ, không thể chấp nhận
 * ───────────────────────────────────────────────────────────── */
typedef enum {
    AQ_UNKNOWN   = 0,   /* Warmup / window chưa đủ dữ liệu                   */
    AQ_VERY_GOOD = 1,   /* IAQ ≤ 1.9 — Rất tốt (mức mục tiêu lý tưởng)      */
    AQ_GOOD      = 2,   /* IAQ 2.0–2.9 — Tốt, an toàn cho sức khỏe          */
    AQ_MEDIUM    = 3,   /* IAQ 3.0–3.9 — Trung bình                          */
    AQ_POOR      = 4,   /* IAQ 4.0–4.9 — Kém                                 */
    AQ_BAD       = 5,   /* IAQ ≥ 5.0   — Rất tệ, không thể chấp nhận        */
} AirQuality_t;

/* ─────────────────────────────────────────────────────────────
 * DATA PACKET
 *
 * Layout (56 bytes, #pragma pack(1)):
 *   Timestamp     :  7 bytes  (year u16 + month/day/hour/min/sec u8×5)
 *   Raw values    : 16 bytes  (iaq/tvoc/eco2/etoh float×4)
 *   Filtered vals : 16 bytes  (iaq/tvoc/eco2/etoh float×4)
 *   Predicted vals: 16 bytes  (iaq/tvoc/eco2/etoh float×4, -1.0f = belum siap)
 *   Air quality   :  1 byte   (AirQuality_t, 0–5)
 *   ─────────────────────────────────────────────
 *   Total payload : 56 bytes
 *   Frame (+ 0xAA / 0x55) : 58 bytes @ 9600 baud ≈ 60 ms
 *
 * Giá trị sentinel:
 *   -1.0f  → cảm biến đang warmup hoặc window NN chưa đủ mẫu
 *   AQ_UNKNOWN (0) → tương ứng khi pred field = -1.0f
 * ───────────────────────────────────────────────────────────── */
#pragma pack(push, 1)
typedef struct {

    /* Timestamp (7 bytes) */
    uint16_t year;
    uint8_t  month;
    uint8_t  day;
    uint8_t  hour;
    uint8_t  minute;
    uint8_t  second;

    /* Raw sensor output from ZMOD4410 (16 bytes) */
    float    iaq_raw;
    float    tvoc_raw;
    float    eco2_raw;
    float    etoh_raw;

    /* Filtered values — Median + EMA (16 bytes) */
    float    iaq_filt;
    float    tvoc_filt;
    float    eco2_filt;
    float    etoh_filt;

    /* NN predicted values — MLP sliding window (16 bytes)
     * Giá trị -1.0f khi window chưa đủ NN_WINDOW mẫu hợp lệ */
    float    iaq_pred;
    float    tvoc_pred;
    float    eco2_pred;
    float    etoh_pred;

    /* Air quality classification (1 byte) — xem AirQuality_t */
    uint8_t  air_quality;

} SystemData_t;
#pragma pack(pop)

/* Kiểm tra tại compile-time: payload phải đúng 56 bytes */
_Static_assert(sizeof(SystemData_t) == 56,
    "SystemData_t size mismatch — kiểm tra #pragma pack(1) và các field!");

#endif /* APP_DATA_H_ */
