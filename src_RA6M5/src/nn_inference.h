/**
 * @file    nn_inference.h
 * @brief   MLP inference module cho RA6M5 — sliding window + forward pass.
 *
 * Phân biệt rõ 2 file:
 *   nn_weights.h    — hằng số tự sinh từ Python (ROM/Flash), KHÔNG sửa tay
 *   nn_inference.h  — API module này (sliding window, predict, reset)
 *
 * Cách dùng:
 *   1. Đặt nn_weights.h (từ export_nn_mcu.py) cùng thư mục
 *   2. #include "nn_inference.h" trong task đọc sensor
 *   3. Gọi nn_window_push() mỗi lần có mẫu filt hợp lệ
 *   4. Gọi nn_predict() để lấy dự đoán khi window đủ
 *
 * RAM tĩnh:
 *   - Sliding window: NN_WINDOW × NN_N_FEATURES × 4 bytes
 *   - 2 activation buffer: 2 × MAX_HIDDEN_NODES × 4 bytes
 *   - Input vector: NN_INPUT_SIZE × 4 bytes
 *   Tổng ≈ vài KB — RA6M5 (512KB SRAM) hoàn toàn dư dả.
 */

#ifndef NN_INFERENCE_H
#define NN_INFERENCE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>
#include "nn_weights.h"   /* NN_WINDOW, NN_INPUT_SIZE, NN_OUTPUT_SIZE, NN_N_FEATURES,
                             NN_N_LAYERS, NN_LAYER_DIMS, W*_T, B*, SCALER_MIN/SCALE */

/* =========================================================
 * KIỂU DỮ LIỆU KẾT QUẢ
 * ========================================================= */

/**
 * Kết quả dự đoán từ MLP, đã denormalize về đơn vị vật lý.
 * Các giá trị là dự đoán tại thời điểm +NN_HORIZON bước sau hiện tại.
 */
typedef struct {
    float iaq_filt;    /* IAQ  dự đoán [1.0 – 5.0]         */
    float tvoc_filt;   /* TVOC dự đoán [mg/m³]              */
    float eco2_filt;   /* eCO2 dự đoán [400 – 5000 ppm]     */
    float etoh_filt;   /* EtOH dự đoán [ppm]                */
} nn_prediction_t;

/**
 * Mã trả về từ nn_predict().
 */
typedef enum {
    NN_OK            = 0,   /* Dự đoán thành công                         */
    NN_ERR_NOT_READY = 1,   /* Chưa đủ NN_WINDOW mẫu hợp lệ              */
    NN_ERR_WARMUP    = 2,   /* Có mẫu warmup (-1.0f) trong window          */
} nn_status_t;

/* =========================================================
 * API
 * ========================================================= */

/**
 * @brief Khởi tạo module inference. Gọi 1 lần khi khởi động.
 *
 * Reset sliding window, xóa toàn bộ mẫu cũ.
 */
void nn_inference_init(void);

/**
 * @brief Nạp 1 mẫu mới vào sliding window.
 *
 * Chỉ gọi khi new_data_available = 1 VÀ các giá trị filt hợp lệ (≥ 0).
 * Nếu có giá trị âm (warmup sentinel), hàm tự động reject và trả false.
 *
 * @param iaq_filt   IAQ  đã lọc (Median+EMA)
 * @param tvoc_filt  TVOC đã lọc
 * @param eco2_filt  eCO2 đã lọc
 * @param etoh_filt  EtOH đã lọc
 * @return true  nếu mẫu hợp lệ và được nạp vào window
 * @return false nếu có giá trị âm (warmup) → không nạp
 */
bool nn_window_push(float iaq_filt, float tvoc_filt,
                    float eco2_filt, float etoh_filt);

/**
 * @brief Kiểm tra window đã đủ NN_WINDOW mẫu chưa.
 *
 * @return true  khi window đầy → nn_predict() có thể gọi
 * @return false khi chưa đủ mẫu
 */
bool nn_window_ready(void);

/**
 * @brief Số mẫu hiện có trong window (0 đến NN_WINDOW).
 */
uint16_t nn_window_count(void);

/**
 * @brief Thực hiện forward pass và trả kết quả dự đoán.
 *
 * Phải gọi nn_window_ready() trước để đảm bảo window đủ mẫu.
 * Hàm không thay đổi trạng thái window (read-only với window).
 *
 * @param[out] out  Con trỏ tới nn_prediction_t nhận kết quả.
 *                  Không được NULL.
 * @return NN_OK            nếu thành công
 * @return NN_ERR_NOT_READY nếu window chưa đủ NN_WINDOW mẫu
 * @return NN_ERR_WARMUP    nếu phát hiện giá trị âm trong window
 */
nn_status_t nn_predict(nn_prediction_t *out);

/**
 * @brief Reset hoàn toàn sliding window (vd: sau bus recovery ZMOD).
 *
 * Tương đương nn_inference_init() nhưng tên rõ nghĩa hơn khi gọi
 * trong recovery flow.
 */
void nn_window_reset(void);

#ifdef __cplusplus
}
#endif

#endif /* NN_INFERENCE_H */
