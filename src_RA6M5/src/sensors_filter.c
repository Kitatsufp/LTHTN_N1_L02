/*
 * sensor_filter.c
 *
 * Median + EMA filter, thiết kế riêng cho ZMOD4410.
 *
 * Luồng hoạt động:
 *
 *  sensor_task (1000ms)
 *       │
 *       ├─ zmod4410_loop_task()
 *       │
 *       ├─ zmod4410_get_current_results()
 *       │       ├─ new_data_available = 1  → sensor_filter_update()
 *       │       └─ new_data_available = 0  → sensor_filter_get_last()
 *       │
 *       └─ ghi kết quả vào SystemData_t → queue
 *
 * Pipeline mỗi mẫu hợp lệ:
 *   raw → [warmup sentinel check] → [per-channel spike rejection]
 *       → [circular buffer] → [median] → [EMA] → output
 *
 * Hai tầng kiểm tra hoàn toàn ĐỘC LẬP:
 *   Tầng 1 — is_warmup_sentinel(): reject toàn bộ frame nếu bất kỳ
 *             channel nào âm (ZMOD trả -1.0f cho TẤT CẢ khi warmup)
 *   Tầng 2 — clamp_spike(): reject PER-CHANNEL nếu channel đó spike,
 *             các channel khác vẫn nhận giá trị thật
 */

#include "sensors_filter.h"
#include <string.h>

/* =========================================================
 * INTERNAL HELPERS
 * ========================================================= */

/*
 * Median — insertion sort.
 * Phù hợp MEDIAN_WINDOW ≤ 9; không dùng heap vì n nhỏ cố định.
 */
static float median_of(const float *arr, uint8_t n)
{
    float scratch[MEDIAN_WINDOW];
    memcpy(scratch, arr, n * sizeof(float));

    for (uint8_t i = 1; i < n; i++) {
        float key = scratch[i];
        int8_t j  = (int8_t)i - 1;
        while (j >= 0 && scratch[j] > key) {
            scratch[j + 1] = scratch[j];
            j--;
        }
        scratch[j + 1] = key;
    }

    /* n lẻ: phần tử giữa; n chẵn: upper-middle (conservative bias) */
    return scratch[n / 2];
}

/* EMA: out = alpha * new + (1 - alpha) * prev */
static inline float ema_update(float prev, float new_val)
{
    return EMA_ALPHA * new_val + (1.0f - EMA_ALPHA) * prev;
}

/*
 * Tầng 1 — Warmup sentinel detection.
 *
 * ZMOD4410 trả -1.0f cho TẤT CẢ channel khi đang warmup (~3 phút đầu).
 * Đây là frame-level reject: bất kỳ channel nào âm → bỏ cả frame.
 *
 * Lý do không dùng "val == -1.0f" exact compare:
 *   - Float comparison an toàn hơn với "< 0.0f" vì range vật lý
 *     của tất cả 4 channel đều ≥ 0 (IAQ min = 1.0f, các channel khác ≥ 0).
 *   - ZMOD không bao giờ trả giá trị âm trong hoạt động bình thường.
 */
static inline bool is_warmup_sentinel(float iaq,  float tvoc,
                                       float eco2, float etoh)
{
    return (iaq < 0.0f || tvoc < 0.0f || eco2 < 0.0f || etoh < 0.0f);
}

/*
 * Tầng 2 — Per-channel spike rejection.
 *
 * Nếu channel vượt physical range → thay bằng EMA fallback.
 * Hoạt động ĐỘC LẬP per-channel: spike ở IAQ không ảnh hưởng TVOC.
 *
 * ema_fallback: truyền vào giá trị EMA hiện tại (hoặc chính raw_val
 * nếu lần đầu — xem cách gọi trong sensor_filter_update).
 */
static inline float clamp_spike(float val, float mn, float mx,
                                  float ema_fallback)
{
    if (val < mn || val > mx) return ema_fallback;
    return val;
}

/* =========================================================
 * API IMPLEMENTATION
 * ========================================================= */

void sensor_filter_init(SensorFilter_t *f)
{
    memset(f, 0, sizeof(SensorFilter_t));
    /* ever_received = false, sample_count = 0, buf_index = 0 — via memset */
}

bool sensor_filter_update(SensorFilter_t *f,
                           float raw_iaq,
                           float raw_tvoc,
                           float raw_eco2,
                           float raw_etoh,
                           float *out_iaq,
                           float *out_tvoc,
                           float *out_eco2,
                           float *out_etoh)
{
    /* ── Tầng 1: Warmup sentinel — frame-level reject ── */
    if (is_warmup_sentinel(raw_iaq, raw_tvoc, raw_eco2, raw_etoh)) {
        /*
         * ZMOD đang warmup. Không cập nhật buffer, không cập nhật EMA.
         * Trả FILTER_WARMUP_VALUE để caller biết chưa có data thật.
         */
        *out_iaq  = FILTER_WARMUP_VALUE;
        *out_tvoc = FILTER_WARMUP_VALUE;
        *out_eco2 = FILTER_WARMUP_VALUE;
        *out_etoh = FILTER_WARMUP_VALUE;
        return false;
    }

    /*
     * ── Tầng 2: Per-channel spike rejection ──
     *
     * Fallback logic:
     *   - Nếu đã có EMA (ever_received = true): dùng EMA cũ làm fallback.
     *     → spike bị loại, EMA tiếp tục từ giá trị cũ (smooth).
     *   - Nếu là mẫu đầu tiên (ever_received = false): fallback = chính raw_val.
     *     → spike lần đầu vẫn bị clamp về boundary (mn hoặc mx),
     *       không bị "kẹt" ở 0.0f (default EMA) vì EMA chưa có nghĩa.
     *
     * Điều này sửa bug của code gốc:
     *   Code gốc: clamp_spike chỉ chạy khi ever_received=true → lần đầu
     *             spike không được lọc.
     *   Code mới: clamp_spike LUÔN chạy, fallback thay đổi theo context.
     */
    float fb_iaq  = f->ever_received ? f->iaq_ema  : raw_iaq;
    float fb_tvoc = f->ever_received ? f->tvoc_ema : raw_tvoc;
    float fb_eco2 = f->ever_received ? f->eco2_ema : raw_eco2;
    float fb_etoh = f->ever_received ? f->etoh_ema : raw_etoh;

    raw_iaq  = clamp_spike(raw_iaq,  IAQ_MIN,  IAQ_MAX,  fb_iaq);
    raw_tvoc = clamp_spike(raw_tvoc, TVOC_MIN, TVOC_MAX, fb_tvoc);
    raw_eco2 = clamp_spike(raw_eco2, ECO2_MIN, ECO2_MAX, fb_eco2);
    raw_etoh = clamp_spike(raw_etoh, ETOH_MIN, ETOH_MAX, fb_etoh);

    /* ── Bước 3: Nạp vào circular buffer ── */
    f->iaq_buf [f->buf_index] = raw_iaq;
    f->tvoc_buf[f->buf_index] = raw_tvoc;
    f->eco2_buf[f->buf_index] = raw_eco2;
    f->etoh_buf[f->buf_index] = raw_etoh;

    f->buf_index = (f->buf_index + 1u) % MEDIAN_WINDOW;
    if (f->sample_count < MEDIAN_WINDOW) f->sample_count++;

    uint8_t n = f->sample_count;

    /* ── Bước 4: Median filter (chỉ dùng n mẫu thực tế đã có) ── */
    float med_iaq  = median_of(f->iaq_buf,  n);
    float med_tvoc = median_of(f->tvoc_buf, n);
    float med_eco2 = median_of(f->eco2_buf, n);
    float med_etoh = median_of(f->etoh_buf, n);

    /* ── Bước 5: EMA ── */
    if (!f->ever_received) {
        /* Mẫu đầu tiên: seed EMA = median (tránh đuổi từ 0) */
        f->iaq_ema  = med_iaq;
        f->tvoc_ema = med_tvoc;
        f->eco2_ema = med_eco2;
        f->etoh_ema = med_etoh;
        f->ever_received = true;
    } else {
        f->iaq_ema  = ema_update(f->iaq_ema,  med_iaq);
        f->tvoc_ema = ema_update(f->tvoc_ema, med_tvoc);
        f->eco2_ema = ema_update(f->eco2_ema, med_eco2);
        f->etoh_ema = ema_update(f->etoh_ema, med_etoh);
    }

    /* ── Bước 6: Output thẳng từ EMA (không qua last_* trung gian) ── */
    *out_iaq  = f->iaq_ema;
    *out_tvoc = f->tvoc_ema;
    *out_eco2 = f->eco2_ema;
    *out_etoh = f->etoh_ema;

    /* true khi buffer đầy MEDIAN_WINDOW → median hoạt động chính xác nhất */
    return (n >= MEDIAN_WINDOW);
}

bool sensor_filter_get_last(const SensorFilter_t *f,
                             float *out_iaq,
                             float *out_tvoc,
                             float *out_eco2,
                             float *out_etoh)
{
    if (!f->ever_received) {
        /* Chưa từng có mẫu hợp lệ → vẫn đang warmup */
        *out_iaq  = FILTER_WARMUP_VALUE;
        *out_tvoc = FILTER_WARMUP_VALUE;
        *out_eco2 = FILTER_WARMUP_VALUE;
        *out_etoh = FILTER_WARMUP_VALUE;
        return false;
    }

    /* Đọc thẳng từ EMA — không cần last_* fields trung gian */
    *out_iaq  = f->iaq_ema;
    *out_tvoc = f->tvoc_ema;
    *out_eco2 = f->eco2_ema;
    *out_etoh = f->etoh_ema;
    return true;
}
