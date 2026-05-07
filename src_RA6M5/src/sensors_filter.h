/* sensor_filter.h */
#ifndef SENSOR_FILTER_H
#define SENSOR_FILTER_H

#include <stdint.h>
#include <stdbool.h>

/* ── Tuning ── */
#define MEDIAN_WINDOW       5           // Số mẫu median (lẻ khuyến nghị)
#define EMA_ALPHA           0.3f        // EMA smoothing factor

/* ── Physical range cho spike rejection (per-channel) ── */
// Theo ZMOD4410 Datasheet:
// IAQ: 1.0 – 5.0 (UBA Level 1–5)
// TVOC: 0 – 10000 ppb (= 0–10 mg/m³)
// eCO2: 400 – 5000 ppm
// EtOH equivalent: 0 – 1000 ppm
#define IAQ_MIN     1.0f
#define IAQ_MAX     5.0f
#define TVOC_MIN    0.0f
#define TVOC_MAX    10000.0f
#define ECO2_MIN    400.0f
#define ECO2_MAX    5000.0f
#define ETOH_MIN    0.0f
#define ETOH_MAX    1000.0f

/* ── Sentinel ── */
#define FILTER_WARMUP_VALUE     (-1.0f)  // Giá trị trả ra khi chưa có data hợp lệ

/* ── Struct (bỏ last_* fields như phân tích) ── */
typedef struct {
    /* Circular buffer cho median */
    float    iaq_buf [MEDIAN_WINDOW];
    float    tvoc_buf[MEDIAN_WINDOW];
    float    eco2_buf[MEDIAN_WINDOW];
    float    etoh_buf[MEDIAN_WINDOW];

    uint8_t  buf_index;      // Vị trí ghi tiếp theo
    uint8_t  sample_count;   // Số mẫu hợp lệ đã nạp (max = MEDIAN_WINDOW)

    /* EMA state — đọc thẳng khi cần get_last() */
    float    iaq_ema;
    float    tvoc_ema;
    float    eco2_ema;
    float    etoh_ema;

    bool     ever_received;  // true sau khi có mẫu hợp lệ đầu tiên

} SensorFilter_t;

/* ── API ── */
void sensor_filter_init(SensorFilter_t *f);

bool sensor_filter_update(SensorFilter_t *f,
                          float raw_iaq,
                          float raw_tvoc,
                          float raw_eco2,
                          float raw_etoh,
                          float *out_iaq,
                          float *out_tvoc,
                          float *out_eco2,
                          float *out_etoh);

bool sensor_filter_get_last(const SensorFilter_t *f,
                            float *out_iaq,
                            float *out_tvoc,
                            float *out_eco2,
                            float *out_etoh);

#endif /* SENSOR_FILTER_H */
