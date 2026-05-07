/*
 * ra6m5_i2c.c
 *
 * Thư viện I2C tối ưu cho RA6M5 kết nối ZMOD4410
 * - Bổ sung kéo chân RES_N xuống LOW khi Bus Recovery (chuẩn ZMOD4410)
 * - Sử dụng cờ WAIT = 1 xuyên suốt quá trình đọc Burst Read
 * - Đảm bảo ngắt timeout (không bao giờ treo hệ thống ở vòng lặp while)
 * - Ghi cờ ACKWP trước ACKBT để tuân thủ RA6M5 User Manual
 */

#include "ra6m5_i2c.h"
#include "hal_data.h"

/* FreeRTOS Includes */
#include "FreeRTOS.h"
#include "task.h"

/* =========================================================
 * PHẦN 1: TIỆN ÍCH THỜI GIAN
 * ========================================================= */

uint32_t millis(void) {
    if (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
        return 0;
    }
    return xTaskGetTickCount() * portTICK_PERIOD_MS;
}

void i2c_common_delay_ms(volatile uint32_t ms) {
    if (xTaskGetSchedulerState() != taskSCHEDULER_NOT_STARTED) {
        vTaskDelay(pdMS_TO_TICKS(ms));
    } else {
        R_BSP_SoftwareDelay(ms, BSP_DELAY_UNITS_MILLISECONDS);
    }
}

void i2c_recovery_delay_us(void) {
    for (volatile int i = 0; i < 2000; i++);
}

/* =========================================================
 * PHẦN 2: BUS RECOVERY CHUẨN CHO ZMOD4410
 * ========================================================= */

void i2c_bus_recovery(void) {
    /* 1. Đưa SCL/SDA về GPIO, tắt chức năng IIC */
    R_PMISC->PWPR = 0; R_PMISC->PWPR = 0x40;

    SCL_PIN_PFS &= ~(1U << 16);
    SDA_PIN_PFS &= ~(1U << 16);

    /* Set PODR=0 trước khi chuyển sang output (tránh glitch) */
    SCL_PIN_PFS &= ~1U;
    SDA_PIN_PFS &= ~1U;

    /* Ban đầu để input (Hi-Z) */
    SCL_PIN_PFS &= ~(1U << 2);
    SDA_PIN_PFS &= ~(1U << 2);

    /* 2. KÉO CHÂN RES_N (P307) CỦA ZMOD4410 XUỐNG MỨC LOW
     * Bắt buộc theo ZMOD4410 Datasheet trang 21 */
    R_PFS->PORT[3].PIN[7].PmnPFS_b.PDR  = 1; /* Output */
    R_PFS->PORT[3].PIN[7].PmnPFS_b.PODR = 0; /* Kéo LOW */
    R_PMISC->PWPR = 0x80; // Tạm khóa

    i2c_common_delay_ms(2); // Đợi ZMOD4410 nhận tín hiệu reset

    /* 3. Tạo 9 xung clock để giải phóng SDA bị treo */
    for (int i = 0; i < 9; i++) {
        SCL_PIN_PFS |= (1U << 2);   /* Output LOW */
        i2c_common_delay_ms(1);
        SCL_PIN_PFS &= ~(1U << 2);  /* Input Hi-Z (Kéo lên HIGH nhờ trở kéo lên) */
        i2c_common_delay_ms(1);
    }

    /* 4. Tạo STOP condition bằng bit-bang */
    SCL_PIN_PFS |= (1U << 2);   // SCL LOW
    i2c_recovery_delay_us();
    SDA_PIN_PFS |= (1U << 2);   // SDA LOW
    i2c_recovery_delay_us();
    SCL_PIN_PFS &= ~(1U << 2);  // SCL HIGH
    i2c_recovery_delay_us();
    SDA_PIN_PFS &= ~(1U << 2);  // SDA HIGH -> Tạo sự kiện STOP
    i2c_recovery_delay_us();

    /* 5. THẢ CHÂN RES_N (P307) LÊN HIGH
     * Cho phép ZMOD4410 hoạt động trở lại */
    R_PMISC->PWPR = 0; R_PMISC->PWPR = 0x40;
    R_PFS->PORT[3].PIN[7].PmnPFS_b.PODR = 1;
R_PMISC->PWPR = 0x80;

    i2c_common_delay_ms(50); // Đợi ZMOD boot lại hoàn toàn

    /* 6. Restore lại chức năng IIC cho pin */
    R_PMISC->PWPR = 0x00;
    R_PMISC->PWPR = 0x40;

    // Step 3: PMR = 0 trước (đã làm ở đầu recovery, nhưng đặt tường minh)
    R_PFS->PORT[4].PIN[0].PmnPFS_b.PMR  = 0;
    // Step 4: Set PSEL
    R_PFS->PORT[4].PIN[0].PmnPFS_b.PSEL = 0x07;
    R_PFS->PORT[4].PIN[0].PmnPFS_b.NCODR = 1;
    // Step 5: Set PMR = 1
    R_PFS->PORT[4].PIN[0].PmnPFS_b.PMR  = 1;

    R_PFS->PORT[4].PIN[1].PmnPFS_b.PMR  = 0;
    R_PFS->PORT[4].PIN[1].PmnPFS_b.PSEL = 0x07;
    R_PFS->PORT[4].PIN[1].PmnPFS_b.NCODR = 1;
    R_PFS->PORT[4].PIN[1].PmnPFS_b.PMR  = 1;

    R_PMISC->PWPR = 0x00;
    R_PMISC->PWPR = 0x80;
}

/* =========================================================
 * PHẦN 3: HÀM MỨC THẤP
 * ========================================================= */

/*
 * Chờ cờ với timeout an toàn. Trả về 0 nếu thành công, -1 nếu timeout.
 */
int32_t i2c_wait_flag(volatile uint8_t *reg, uint8_t flag, uint8_t expected_val) {
    volatile uint32_t timeout = 100000;
    while (timeout--) {
        if (((*reg) & flag) == expected_val) return 0;
    }
    return -1; /* Timeout, giúp hệ thống không bị treo cứng */
}

/* Khởi tạo IIC0 ở chế độ Master 100kHz */
void i2c_common_init(void) {
    /* Mặc định cấu hình pin đã làm trong recovery hoặc board init */

    R_BSP_MODULE_START(FSP_IP_IIC, 0);

    /* Reset module IIC */
    R_IIC0->ICCR1 = 0x00;
    R_IIC0->ICCR1 = 0x40;
    for (volatile int i = 0; i < 100; i++);
    R_IIC0->ICCR1 = 0xC0;
    for (volatile int i = 0; i < 100; i++);

    /* Thiết lập tốc độ 100kHz (PCLKB = 50MHz, CKS = 3) */
    R_IIC0->ICMR1 = 0x30;
    R_IIC0->ICBRH = 28;
    R_IIC0->ICBRL = 28;

    /* Các cấu hình khác */
    R_IIC0->ICSER  = 0x00;
    R_IIC0->ICMR2  = 0x00;
    R_IIC0->ICMR3  = 0x00;
    R_IIC0->ICFER  = (1 << 4) | (1 << 6); /* NACKE + SCLE */
    R_IIC0->ICIER  = 0x00;

    /* Bật module */
    R_IIC0->ICCR1 = 0x80;
}

void i2c_common_start(void) {
    i2c_wait_flag(&(R_IIC0->ICCR2), IIC_ICCR2_BBSY, 0);
    R_IIC0->ICCR2 |= IIC_ICCR2_ST;
}

void i2c_common_repeated_start(void) {
    i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_TEND, IIC_ICSR2_TEND);
    R_IIC0->ICCR2 |= IIC_ICCR2_RS;
    i2c_wait_flag(&(R_IIC0->ICCR2), IIC_ICCR2_RS, 0);
    i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_TDRE, IIC_ICSR2_TDRE);
}

void i2c_common_stop(void) {
    i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_TEND, IIC_ICSR2_TEND);
    R_IIC0->ICCR2 |= IIC_ICCR2_SP;
    i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_STOP, IIC_ICSR2_STOP);
    R_IIC0->ICSR2 &= ~(IIC_ICSR2_NACKF | IIC_ICSR2_STOP);
}

int8_t i2c_common_write_byte_raw(uint8_t data) {
    if (i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_TDRE, IIC_ICSR2_TDRE) != 0) return -1;
    R_IIC0->ICDRT = data;
    return 0;
}
int8_t i2c_common_check_NACKF(void) {
    if (R_IIC0->ICSR2 & IIC_ICSR2_NACKF) {
        R_IIC0->ICCR2 |= IIC_ICCR2_SP;
        i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_STOP, IIC_ICSR2_STOP);
        R_IIC0->ICSR2 &= ~(IIC_ICSR2_NACKF | IIC_ICSR2_STOP);
        return -1;
    }
    return 0;
}

/* =========================================================
 * PHẦN 4: HÀM MỨC CAO
 * ========================================================= */

int8_t i2c_common_write_reg(uint8_t slave_addr, uint8_t reg_addr, uint8_t *data_buf, uint8_t len) {
    i2c_common_start();

    if (i2c_common_write_byte_raw((uint8_t)(slave_addr << 1)) != 0) {
        i2c_common_stop(); return -1;
    }
    if (i2c_common_check_NACKF() != 0) return -1;

    if (i2c_common_write_byte_raw(reg_addr) != 0) {
        i2c_common_stop(); return -1;
    }
    if (i2c_common_check_NACKF() != 0) return -1;

    for (uint8_t i = 0; i < len; i++) {
        if (i2c_common_write_byte_raw(data_buf[i]) != 0) {
            i2c_common_stop(); return -1;
        }
        if (i2c_common_check_NACKF() != 0) return -1;
    }

    i2c_common_stop();
    return 0;
}

/*
 * ĐỌC NHIỀU BYTE (READ BURST) TỐI ƯU
 * - Sử dụng cờ WAIT = 1 xuyên suốt để bắt phần cứng chờ phần mềm
 * - An toàn tuyệt đối khỏi Race Condition
 * - Có timeout bảo vệ vòng lặp chờ
 */
int8_t i2c_common_read_burst(uint8_t slave_addr_read, uint8_t *buffer, uint16_t length) {
    if (length == 0) return 0;

    /* Gửi địa chỉ Slave (Read) */
    if (i2c_common_write_byte_raw(slave_addr_read) != 0) {
        i2c_common_stop();
        return -1;
    }

    if (i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_RDRF, IIC_ICSR2_RDRF) != 0) {
        i2c_common_stop();
        return -1;
    }
    /* Kiểm tra NACK (Phòng trường hợp sensor bị ngắt kết nối) */
    if (i2c_common_check_NACKF() != 0) {
        (void)R_IIC0->ICDRR; /* Dummy read để làm sạch thanh ghi */
        return -1;
    }

    /*
     * Bước 4 - RA6M5 User Manual Ch.31:
     * Sau khi gửi slave address với R/W# = 1, phần cứng tự động:
     *   - Chuyển TRS = 0 (Master Receive Mode) tại cạnh lên của SCL clock thứ 9
     *   - Set RDRF = 1 ngay tại thời điểm đó
     * Phải chờ RDRF = 1 để xác nhận IIC đã vào chế độ nhận TRƯỚC KHI
     * thực hiện Dummy Read. Nếu đọc ICDRR trước khi RDRF = 1, phần cứng
     * chưa kích hoạt quá trình nhận → dữ liệu sai hoặc bus treo.
     */


    /* BẬT WAIT MODE TOÀN HÀNH TRÌNH ĐỂ KIỂM SOÁT BUS AN TOÀN */
    R_IIC0->ICMR3_b.WAIT = 1;

    if (length == 1) {
        /* Trọn gói 1 byte: Mở khóa và set NACK ngay */
        R_IIC0->ICMR3_b.ACKWP = 1;
        R_IIC0->ICMR3_b.ACKBT = 1;

        (void)R_IIC0->ICDRR; /* Dummy read để kích hoạt quá trình nhận */

        if (i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_RDRF, IIC_ICSR2_RDRF) != 0) return -1;
R_IIC0->ICCR2_b.SP = 1; /* Phát STOP */
        buffer[0] = R_IIC0->ICDRR; /* Lấy giá trị */
    }
    else {
        /* Dummy read để kích hoạt nhận byte đầu tiên */
        (void)R_IIC0->ICDRR;

        for (uint16_t i = 0; i < length; i++) {
            /* Chờ nhận xong 1 byte (SCL bị giữ LOW do WAIT=1) */
            if (i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_RDRF, IIC_ICSR2_RDRF) != 0) return -1;

            if (i == (length - 2)) {
                /* Byte sát cuối: Chuẩn bị phát NACK cho byte cuối cùng */
                R_IIC0->ICMR3_b.ACKWP = 1;
                R_IIC0->ICMR3_b.ACKBT = 1;
            }

            if (i == (length - 1)) {
                /* Byte cuối cùng: Phát STOP */
                R_IIC0->ICCR2_b.SP = 1;
            }

            /* Đọc giá trị. Lệnh này sẽ tự động nhả SCL để phần cứng kéo byte tiếp theo */
            buffer[i] = R_IIC0->ICDRR;
        }
    }

    /* Chờ STOP được thực thi xong */
    i2c_wait_flag(&(R_IIC0->ICSR2), IIC_ICSR2_STOP, IIC_ICSR2_STOP);

    /* Xóa các cờ trạng thái lỗi/kết thúc */
    R_IIC0->ICSR2 &= ~(IIC_ICSR2_NACKF | IIC_ICSR2_STOP);

    /* Đặt WAIT về 0 để mở bus cho transaction tiếp theo.
     * Cờ ACKBT tự động bị clear bởi STOP condition nên không cần clear tay */
    R_IIC0->ICMR3_b.WAIT  = 0;

    /* Chờ bus hoàn toàn sẵn sàng */
    i2c_wait_flag(&(R_IIC0->ICCR2), IIC_ICCR2_BBSY, 0);

    return 0;
}

uint8_t i2c_common_read_reg(uint8_t slave_addr, uint8_t reg_addr) {
    uint8_t result = 0;

    i2c_common_start();

    if (i2c_common_write_byte_raw((uint8_t)(slave_addr << 1)) != 0) {
        i2c_common_stop(); return 0;
    }
    if (i2c_common_check_NACKF() != 0) return 0;

    if (i2c_common_write_byte_raw(reg_addr) != 0) {
        i2c_common_stop(); return 0;
    }
    if (i2c_common_check_NACKF() != 0) return 0;

    i2c_common_repeated_start();
    i2c_common_read_burst((uint8_t)((slave_addr << 1) | 0x01), &result, 1);

    return result;
}
