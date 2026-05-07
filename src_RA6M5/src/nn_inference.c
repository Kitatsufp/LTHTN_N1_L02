/**
 * @file    nn_inference.c
 * @brief   MLP inference — sliding window + forward pass cho RA6M5.
 *
 * Không malloc. Không dependency ngoài math.h + string.h.
 * Tất cả buffer là static → sống trong BSS segment (không tốn stack).
 *
 * Kiến trúc forward pass:
 *   input[NN_INPUT_SIZE]
 *     → [Dense + activation] × (NN_N_LAYERS - 1)   ← hidden layers
 *     → [Dense + identity]                           ← output layer
 *     → denormalize → nn_prediction_t
 *
 * Buffer strategy:
 *   Dùng 2 buffer tĩnh (buf_a, buf_b) xen kẽ nhau qua từng layer.
 *   Kích thước = MAX_NODES (node nhiều nhất trong toàn mạng).
 *   Không cần biết trước topology tại compile time nhờ NN_LAYER_DIMS[].
 */

#include "nn_inference.h"

#include <string.h>   /* memcpy  */
#include <math.h>     /* tanhf, expf, fmaxf */

/* =========================================================
 * COMPILE-TIME SAFETY CHECK
 * ========================================================= */

/*
 * NN_MAX_NODES phải được định nghĩa trong nn_weights.h (sinh tự động).
 * Giá trị đúng = max(NN_LAYER_DIMS[]) = max(40, 64, 32, 4) = 64.
 * Nếu Python script chưa sinh field này, định nghĩa fallback tại đây.
 *
 * ⚠️  Fallback 64 dùng cho topology hiện tại (40→64→32→4).
 *     Nếu thay đổi topology, cập nhật lại nn_weights.h cho đúng.
 */
#ifndef NN_MAX_NODES
#  define NN_MAX_NODES  64U   /* fallback: max(40,64,32,4)=64 cho topology hiện tại */
#endif

/*
 * Kiểm tra tại compile time: NN_MAX_NODES phải >= node lớn nhất trong mạng.
 * NN_LAYER_DIMS[1] = 64 (hidden layer 1, lớn nhất trong topology này).
 * Nếu assert fail → NN_MAX_NODES trong nn_weights.h bị sai → buffer overflow!
 *
 * RA6M5 Cortex-M33: đảm bảo biên dịch với cờ FPU:
 *   -mfpu=fpv5-sp-d16 -mfloat-abi=hard -O2
 * để float32 dùng hardware FPU (không dùng soft-float emulation).
 */
_Static_assert(NN_MAX_NODES >= 64U,
    "NN_MAX_NODES quá nhỏ: buf_a/buf_b sẽ bị tràn khi forward pass qua hidden layer 64 nodes!");

/* =========================================================
 * STATE TĨNH — SLIDING WINDOW
 * ========================================================= */

/*
 * Circular buffer lưu NN_WINDOW × NN_N_FEATURES float.
 * Layout: window_buf[slot][feature_idx]
 *   slot 0..NN_WINDOW-1, feature: {iaq, tvoc, eco2, etoh}
 *
 * Cách đọc theo thứ tự cũ→mới:
 *   slot = (write_head + i) % NN_WINDOW  với i = 0..NN_WINDOW-1
 *   slot 0 sau khi expand = mẫu CŨ NHẤT
 */
static float    window_buf[NN_WINDOW][NN_N_FEATURES];
static uint16_t write_head  = 0;    /* vị trí ghi kế tiếp (vòng tròn) */
static uint16_t fill_count  = 0;    /* số slot đã có data (0..NN_WINDOW) */

/* =========================================================
 * ACTIVATION FUNCTIONS
 * ========================================================= */

/*
 * Chọn activation theo nn_weights.h:
 *   NN_HIDDEN_ACTIVATION  : "relu" / "tanh" / "logistic" / "identity"
 *   NN_OUTPUT_ACTIVATION  : thường "identity"
 *
 * Nếu Python script chưa sinh các define này, dùng relu/identity làm default.
 */

#ifndef NN_HIDDEN_ACTIVATION
#  define NN_HIDDEN_ACTIVATION  0   /* 0=relu, 1=tanh, 2=logistic, 3=identity */
#endif
#ifndef NN_OUTPUT_ACTIVATION
#  define NN_OUTPUT_ACTIVATION  3   /* identity */
#endif

static inline float apply_activation_hidden(float x)
{
#if   NN_HIDDEN_ACTIVATION == 0
    return (x > 0.0f) ? x : 0.0f;                  /* ReLU          */
#elif NN_HIDDEN_ACTIVATION == 1
    return tanhf(x);                                 /* Tanh          */
#elif NN_HIDDEN_ACTIVATION == 2
    return 1.0f / (1.0f + expf(-x));                /* Logistic/Sigmoid */
#else
    return x;                                        /* Identity      */
#endif
}

static inline float apply_activation_output(float x)
{
#if   NN_OUTPUT_ACTIVATION == 0
    return (x > 0.0f) ? x : 0.0f;
#elif NN_OUTPUT_ACTIVATION == 1
    return tanhf(x);
#elif NN_OUTPUT_ACTIVATION == 2
    return 1.0f / (1.0f + expf(-x));
#else
    return x;                                        /* Identity (default) */
#endif
}

/* =========================================================
 * INTERNAL: DENSE LAYER
 * ========================================================= */

/**
 * Tính 1 dense layer:
 *   out[j] = act( B[j] + sum_k( W_T[j * in_size + k] * in_vec[k] ) )
 *
 * W_T lưu theo row-major, mỗi hàng j là trọng số của neuron j
 * (đã transpose so với sklearn lưu W[in, out]).
 *
 * @param in_vec    Input vector, kích thước in_size
 * @param in_size   Số phần tử input
 * @param out_vec   Output vector, kích thước out_size
 * @param out_size  Số phần tử output
 * @param W_T       Trọng số đã transpose, kích thước [out_size * in_size]
 * @param B         Bias vector, kích thước [out_size]
 * @param is_output true nếu đây là output layer (dùng output activation)
 */
static void dense_layer(
    const float * restrict in_vec,  uint16_t in_size,
          float * restrict out_vec, uint16_t out_size,
    const float * restrict W_T,
    const float * restrict B,
    bool is_output)
{
    for (uint16_t j = 0; j < out_size; ++j) {
        float acc = B[j];
        const float *w_row = W_T + (uint32_t)j * in_size;

        /* Dot product — compiler sẽ tự vectorize trên Cortex-M33 với -O2 */
        for (uint16_t k = 0; k < in_size; ++k) {
            acc += w_row[k] * in_vec[k];
        }

        out_vec[j] = is_output ? apply_activation_output(acc)
                               : apply_activation_hidden(acc);
    }
}

/* =========================================================
 * INTERNAL: BUILD INPUT VECTOR
 * ========================================================= */

/*
 * Đọc circular buffer theo thứ tự CŨ→MỚI, normalize, ghi vào input[].
 * Trả false nếu phát hiện giá trị âm (warmup sentinel).
 */
static bool build_input_vector(float *input)
{
    uint16_t idx = 0;

    for (uint16_t t = 0; t < NN_WINDOW; ++t) {
        /* Slot theo thứ tự cũ nhất → mới nhất */
        uint16_t slot = (uint16_t)((write_head + t) % NN_WINDOW);

        for (uint16_t f = 0; f < NN_N_FEATURES; ++f) {
            float val = window_buf[slot][f];

            /* Warmup sentinel: ZMOD trả -1.0f khi chưa ổn định */
            if (val < 0.0f) return false;

            /* Normalize: x_norm = (x - min) * scale — theo MinMaxScaler sklearn */
            float x_norm = (val - SCALER_MIN[f]) * SCALER_SCALE[f];

            /* Clamp [0, 1] để tránh extrapolation ngoài training range */
            if      (x_norm < 0.0f) x_norm = 0.0f;
            else if (x_norm > 1.0f) x_norm = 1.0f;

            input[idx++] = x_norm;
        }
    }

    return true;
}

/* =========================================================
 * PUBLIC API — IMPLEMENTATION
 * ========================================================= */

void nn_inference_init(void)
{
    memset(window_buf, 0, sizeof(window_buf));
    write_head = 0;
    fill_count = 0;
}

void nn_window_reset(void)
{
    nn_inference_init();
}

bool nn_window_push(float iaq_filt, float tvoc_filt,
                    float eco2_filt, float etoh_filt)
{
    /* Reject warmup sentinel */
    if (iaq_filt < 0.0f || tvoc_filt < 0.0f ||
        eco2_filt < 0.0f || etoh_filt < 0.0f) {
        return false;
    }

    /* Ghi vào slot hiện tại */
    window_buf[write_head][0] = iaq_filt;
    window_buf[write_head][1] = tvoc_filt;
    window_buf[write_head][2] = eco2_filt;
    window_buf[write_head][3] = etoh_filt;

    /* Advance pointer vòng tròn */
    write_head = (uint16_t)((write_head + 1U) % NN_WINDOW);

    /* Đếm fill (bão hòa tại NN_WINDOW) */
    if (fill_count < NN_WINDOW) fill_count++;

    return true;
}

bool nn_window_ready(void)
{
    return (fill_count >= NN_WINDOW);
}

uint16_t nn_window_count(void)
{
    return fill_count;
}

nn_status_t nn_predict(nn_prediction_t *out)
{
    /* ── Kiểm tra trạng thái ── */
    if (fill_count < NN_WINDOW) return NN_ERR_NOT_READY;

    /* ── Bước 1: Xây dựng và normalize input vector ── */
    /*
     * ⚠️  THREAD SAFETY: buf_a, buf_b, input là static → KHÔNG gọi hàm này
     * đồng thời từ nhiều RTOS task. Dùng mutex bảo vệ nếu cần đa luồng.
     */
    static float input[NN_INPUT_SIZE];   /* static: không tốn stack */

    if (!build_input_vector(input)) return NN_ERR_WARMUP;

    /* ── Bước 2: Forward pass qua NN_N_LAYERS ── */
    /*
     * Dùng 2 buffer xen kẽ (ping-pong).
     * Kích thước = NN_MAX_NODES (phải >= node nhiều nhất trong mạng).
     * static để không tốn stack (Cortex-M33 stack mặc định 1-4KB).
     */
    static float buf_a[NN_MAX_NODES];
    static float buf_b[NN_MAX_NODES];

    float *buf_in  = buf_a;
    float *buf_out = buf_b;

    /* Layer đầu tiên đọc từ input[], không phải buf_in */
    const float *layer_input = input;
    uint16_t     layer_in_size = NN_INPUT_SIZE;

    /*
     * Mảng pointer tới weights và biases của từng layer.
     * Phải khớp với thứ tự W1_T, B1, W2_T, B2, ... trong nn_weights.h.
     *
     * RA6M5 là Cortex-M33, pointer array trên stack chỉ vài chục byte — OK.
     */
    static const float * const W_layers[NN_N_LAYERS] = {
#if NN_N_LAYERS >= 1
        W1_T,
#endif
#if NN_N_LAYERS >= 2
        W2_T,
#endif
#if NN_N_LAYERS >= 3
        W3_T,
#endif
#if NN_N_LAYERS >= 4
        W4_T,
#endif
#if NN_N_LAYERS >= 5
        W5_T,
#endif
    };
    static const float * const B_layers[NN_N_LAYERS] = {
#if NN_N_LAYERS >= 1
        B1,
#endif
#if NN_N_LAYERS >= 2
        B2,
#endif
#if NN_N_LAYERS >= 3
        B3,
#endif
#if NN_N_LAYERS >= 4
        B4,
#endif
#if NN_N_LAYERS >= 5
        B5,
#endif
    };

    for (uint8_t i = 0; i < NN_N_LAYERS; ++i) {
        uint16_t out_size = NN_LAYER_DIMS[i + 1];
        bool     is_last  = (i == (NN_N_LAYERS - 1));

        dense_layer(layer_input, layer_in_size,
                    buf_out,     out_size,
                    W_layers[i], B_layers[i],
                    is_last);

        /* Swap: output của layer này → input của layer tiếp theo */
        layer_input    = buf_out;
        layer_in_size  = out_size;

        float *tmp = buf_in;
        buf_in     = buf_out;
        buf_out    = tmp;
    }

    /*
     * Sau vòng lặp, layer_input trỏ đến buffer chứa output cuối cùng.
     * (buf_in đã bị swap thành buffer vừa ghi ra — đây là output thật)
     */
    const float *raw_out = layer_input;   /* shape [NN_OUTPUT_SIZE], normalized */

    /* ── Bước 3: Denormalize output về đơn vị vật lý ── */
    /*
     * Công thức nghịch MinMaxScaler:
     *   x = x_norm / scale + min
     *
     * Clamp [0,1] trước denorm để tránh extrapolation lớn.
     */
    float result[NN_OUTPUT_SIZE];

    for (uint8_t f = 0; f < NN_OUTPUT_SIZE; ++f) {
        float x = raw_out[f];
        if      (x < 0.0f) x = 0.0f;
        else if (x > 1.0f) x = 1.0f;
        result[f] = x / SCALER_SCALE[f] + SCALER_MIN[f];
    }

    /* ── Bước 4: Ghi ra struct kết quả ── */
    out->iaq_filt  = result[0];
    out->tvoc_filt = result[1];
    out->eco2_filt = result[2];
    out->etoh_filt = result[3];

    return NN_OK;
}
