#include "sensors.h"
#include "sensors_filter.h"

static zmod_results_t  zmod_res;
static SensorFilter_t  g_zmod_filter;

/* THÊM VÀO: Các biến static để giữ lại giá trị raw gần nhất (Zero-Order Hold).
 * Khởi tạo bằng -1.0f để giữ đúng logic nhận diện Warm-up ban đầu. */
static float last_raw_iaq  = -1.0f;
static float last_raw_tvoc = -1.0f;
static float last_raw_eco2 = -1.0f;
static float last_raw_etoh = -1.0f;

void sensors_init(void)
{
    // ... (Giữ nguyên như cũ)[cite: 6]
    i2c_bus_recovery();
    i2c_common_init();

    sensor_filter_init(&g_zmod_filter);

    uint8_t retry = 0;
    while (zmod4410_init_system() != 0) {
        if (++retry > 3) {
            led_set_color(3);
            vTaskDelay(pdMS_TO_TICKS(5000));
            retry = 0;
        }
        i2c_bus_recovery();
        i2c_common_init();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void sensors_read_all(SystemData_t *data)
{
    /* Drive ZMOD state machine */
    zmod4410_loop_task();
    zmod_res = zmod4410_get_current_results();

    if (zmod_res.new_data_available)
    {
        /* CẬP NHẬT: Vừa gán vào struct, vừa lưu lại vào biến static */
        last_raw_iaq  = data->iaq_raw  = zmod_res.iaq;
        last_raw_tvoc = data->tvoc_raw = zmod_res.tvoc;
        last_raw_eco2 = data->eco2_raw = zmod_res.eco2;
        last_raw_etoh = data->etoh_raw = zmod_res.etoh;

        float filt_iaq, filt_tvoc, filt_eco2, filt_etoh;

        sensor_filter_update(&g_zmod_filter,
                             zmod_res.iaq,
                             zmod_res.tvoc,
                             zmod_res.eco2,
                             zmod_res.etoh,
                             &filt_iaq,
                             &filt_tvoc,
                             &filt_eco2,
                             &filt_etoh);

        data->iaq_filt  = filt_iaq;
        data->tvoc_filt = filt_tvoc;
        data->eco2_filt = filt_eco2;
        data->etoh_filt = filt_etoh;
    }
    else
    {
        /* SỬA LỖI: Dùng lại giá trị raw gần nhất thay vì gán cứng -1.0f */
        data->iaq_raw  = last_raw_iaq;
        data->tvoc_raw = last_raw_tvoc;
        data->eco2_raw = last_raw_eco2;
        data->etoh_raw = last_raw_etoh;

        float filt_iaq, filt_tvoc, filt_eco2, filt_etoh;

        bool has_data = sensor_filter_get_last(&g_zmod_filter,
                                               &filt_iaq,
                                               &filt_tvoc,
                                               &filt_eco2,
                                               &filt_etoh);

        data->iaq_filt  = filt_iaq;
        data->tvoc_filt = filt_tvoc;
        data->eco2_filt = filt_eco2;
        data->etoh_filt = filt_etoh;

        (void)has_data;
    }
}
