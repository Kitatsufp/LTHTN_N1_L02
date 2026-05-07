/*
 * =====================================================
 * ESP32 UART (RA6M5) → FastAPI Web Server
 * =====================================================
 * Thư viện yêu cầu: ArduinoJson
 *
 * ZMOD4410 chỉ có data mới mỗi ~3s, RA6M5 vẫn gửi packet mỗi 1s.
 * Packet giữa các lần đo có iaq_raw = -1.0f (sentinel warmup).
 *
 * Xử lý:
 *   - In CSV toàn bộ packet (monitor đầy đủ)
 *   - Chỉ POST lên web khi field tương ứng >= 0 (có data thật)
 *       /prediction-raw/ → chỉ gửi khi iaq_raw  >= 0
 *       /sensors/        → chỉ gửi khi iaq_filt >= 0
 *       /predictions/    → chỉ gửi khi iaq_pred >= 0
 *
 * Endpoints:
 *   /sensors/          ← iaq_filt, tvoc_filt, eco2_filt, etoh_filt
 *   /predictions/      ← iaq_pred, tvoc_pred, eco2_pred, etoh_pred
 *   /prediction-raw/   ← iaq_raw,  tvoc_raw,  eco2_raw,  etoh_raw
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ArduinoJson.h>
#include "driver/uart.h"

// ── Cấu hình WiFi & Server ──────────────────────────
const char *WIFI_SSID = "Them";
const char *WIFI_PASSWORD = "0703454180";

const char *SERVER_URL = "https://fastapi-web-3.onrender.com";
const char *LOGIN_EMAIL = "string@gmail.com";
const char *LOGIN_PASSWORD = "string";

const unsigned long SEND_INTERVAL_MS = 4000;

// ── Cấu hình UART từ RA6M5 ──────────────────────────
#define DATA_UART_PORT UART_NUM_2
#define DATA_UART_BAUD 9600
#define DATA_UART_RX_PIN 16
#define DATA_UART_TX_PIN 17
#define UART_RX_BUF_SIZE 512

#define START_BYTE 0xAA
#define END_BYTE 0x55

// ── Air Quality codes ────────────────────────────────
#define AQ_UNKNOWN 0U
#define AQ_VERY_GOOD 1U
#define AQ_GOOD 2U
#define AQ_MEDIUM 3U
#define AQ_POOR 4U
#define AQ_BAD 5U

// ── Cấu trúc Data (packed, 56 bytes) ─────────────────
#pragma pack(push, 1)
typedef struct
{
    uint16_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;

    float iaq_raw;
    float tvoc_raw;
    float eco2_raw;
    float etoh_raw;
    float iaq_filt;
    float tvoc_filt;
    float eco2_filt;
    float etoh_filt;
    float iaq_pred;
    float tvoc_pred;
    float eco2_pred;
    float etoh_pred;

    uint8_t air_quality;
} SystemData_t;
#pragma pack(pop)

// ── Biến toàn cục ────────────────────────────────────
String accessToken = "";
unsigned long lastSendTime = 0;

SystemData_t latestData;
bool hasNewData = false;
SemaphoreHandle_t dataMutex;

// ═══════════════════════════════════════════════════
// HELPER: KIỂM TRA GIÁ TRỊ HỢP LỆ
// -1.0f là sentinel warmup từ RA6M5, không gửi lên web
// ═══════════════════════════════════════════════════
static inline bool isValidRaw(const SystemData_t *d) { return d->iaq_raw >= 0.0f; }
static inline bool isValidFilt(const SystemData_t *d) { return d->iaq_filt >= 0.0f; }
static inline bool isValidPred(const SystemData_t *d) { return d->iaq_pred >= 0.0f; }

// ═══════════════════════════════════════════════════
// MONITOR: CSV
// ═══════════════════════════════════════════════════
static const char *aqLabel(uint8_t code)
{
    switch (code)
    {
    case AQ_VERY_GOOD:
        return "Very Good";
    case AQ_GOOD:
        return "Good";
    case AQ_MEDIUM:
        return "Medium";
    case AQ_POOR:
        return "Poor";
    case AQ_BAD:
        return "Bad";
    default:
        return "Unknown";
    }
}

static void printCsvHeader()
{
    Serial.println("Timestamp,"
                   "IAQ_raw,TVOC_raw,eCO2_raw,EtOH_raw,"
                   "IAQ_filt,TVOC_filt,eCO2_filt,EtOH_filt,"
                   "IAQ_pred,TVOC_pred,eCO2_pred,EtOH_pred,"
                   "AirQuality_code,AirQuality_label,"
                   "raw_valid,filt_valid,pred_valid"); // cột trạng thái
}

static void printCsvRow(const SystemData_t *d)
{
    Serial.printf(
        "%04u-%02u-%02u %02u:%02u:%02u,"
        "%.4f,%.4f,%.4f,%.4f,"
        "%.4f,%.4f,%.4f,%.4f,"
        "%.4f,%.4f,%.4f,%.4f,"
        "%u,%s,"
        "%s,%s,%s\n", // trạng thái hợp lệ
        d->year, d->month, d->day,
        d->hour, d->minute, d->second,
        d->iaq_raw, d->tvoc_raw, d->eco2_raw, d->etoh_raw,
        d->iaq_filt, d->tvoc_filt, d->eco2_filt, d->etoh_filt,
        d->iaq_pred, d->tvoc_pred, d->eco2_pred, d->etoh_pred,
        d->air_quality, aqLabel(d->air_quality),
        isValidRaw(d) ? "OK" : "WARMUP",
        isValidFilt(d) ? "OK" : "WARMUP",
        isValidPred(d) ? "OK" : "WARMUP");
}

// ═══════════════════════════════════════════════════
// UART INIT
// ═══════════════════════════════════════════════════
static void uart_data_init()
{
    const uart_config_t cfg = {
        .baud_rate = DATA_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(DATA_UART_PORT,
                                        UART_RX_BUF_SIZE * 2,
                                        UART_RX_BUF_SIZE * 2,
                                        0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(DATA_UART_PORT, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(DATA_UART_PORT,
                                 DATA_UART_TX_PIN,
                                 DATA_UART_RX_PIN,
                                 UART_PIN_NO_CHANGE,
                                 UART_PIN_NO_CHANGE));
}

// ═══════════════════════════════════════════════════
// TASK: NHẬN UART — liên tục, timeout 100ms/byte (CORE 0)
// ═══════════════════════════════════════════════════
void uartRxTask(void *pvParameters)
{
    uint8_t state = 0;
    uint8_t buf_idx = 0;
    uint8_t payload[sizeof(SystemData_t)];
    uint8_t rx_byte;
    int rx_len;

    Serial.println("[UART] RX task started — waiting for packets...");
    printCsvHeader();

    while (1)
    {
        rx_len = uart_read_bytes(DATA_UART_PORT,
                                 &rx_byte, 1,
                                 pdMS_TO_TICKS(100));
        if (rx_len <= 0)
            continue;

        switch (state)
        {
        case 0: /* WAIT_START */
            if (rx_byte == START_BYTE)
            {
                buf_idx = 0;
                memset(payload, 0, sizeof(payload));
                state = 1;
            }
            break;

        case 1: /* READ_PAYLOAD */
            payload[buf_idx++] = rx_byte;
            if (buf_idx >= sizeof(SystemData_t))
                state = 2;
            break;

        case 2: /* WAIT_END */
            if (rx_byte == END_BYTE)
            {
                SystemData_t tmp;
                memcpy(&tmp, payload, sizeof(SystemData_t));
                Serial.write(START_BYTE);
                Serial.write(payload, sizeof(SystemData_t));
                Serial.write(END_BYTE);
                // In CSV đầy đủ — kể cả packet warmup
                printCsvRow(&tmp);

                // Chỉ cập nhật latestData nếu có ít nhất 1 field hợp lệ
                if (isValidRaw(&tmp) || isValidFilt(&tmp) || isValidPred(&tmp))
                {
                    if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE)
                    {
                        latestData = tmp;
                        hasNewData = true;
                        xSemaphoreGive(dataMutex);
                    }
                }

                const uint8_t ack = 'A';
                uart_write_bytes(DATA_UART_PORT, (const char *)&ack, 1);
            }
            else
            {
                Serial.printf("[UART] Bad END byte: 0x%02X — packet dropped\n", rx_byte);
            }
            state = 0;
            break;

        default:
            state = 0;
            break;
        }
    }
}

// ═══════════════════════════════════════════════════
// KHAI BÁO TRƯỚC
// ═══════════════════════════════════════════════════
void connectWiFi();
bool loginToServer();
bool postJson(const char *path, float iaq, float tvoc, float eco2, float etoh);
bool sendSensorData(float iaq, float tvoc, float eco2, float etoh);
bool sendPredictionData(float iaq, float tvoc, float eco2, float etoh);
bool sendPredictionRawData(float iaq, float tvoc, float eco2, float etoh);

// ═══════════════════════════════════════════════════
// SETUP
// ═══════════════════════════════════════════════════
void setup()
{
    Serial.begin(115200);
    delay(500);
    Serial.println("\n=== ESP32 IAQ SENDER & UART RX ===");

    dataMutex = xSemaphoreCreateMutex();
    uart_data_init();

    xTaskCreatePinnedToCore(
        uartRxTask, "UART_RX",
        4096, NULL, 5, NULL, 0);

    connectWiFi();

    if (loginToServer())
    {
        Serial.println("[AUTH] Đăng nhập thành công!");
    }
    else
    {
        Serial.println("[AUTH] Đăng nhập thất bại.");
    }
}

// ═══════════════════════════════════════════════════
// LOOP — chỉ gửi field nào có giá trị hợp lệ (>= 0)
// ═══════════════════════════════════════════════════
void loop()
{
    if (WiFi.status() != WL_CONNECTED)
    {
        Serial.println("[WIFI] Mất kết nối...");
        connectWiFi();
        return;
    }

    if (millis() - lastSendTime >= SEND_INTERVAL_MS || lastSendTime == 0)
    {

        if (!hasNewData)
        {
            Serial.println("[WAIT] Chưa nhận được gói tin hợp lệ nào từ MCU...");
            delay(1000);
            return;
        }

        lastSendTime = millis();
        SystemData_t d;

        if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE)
        {
            d = latestData;
            xSemaphoreGive(dataMutex);
        }

        bool ok_raw = true;
        bool ok_filt = true;
        bool ok_pred = true;

        // ── Chỉ gửi khi field hợp lệ (>= 0), skip nếu vẫn warmup ──
        if (isValidRaw(&d))
        {
            ok_raw = sendPredictionRawData(d.iaq_raw, d.tvoc_raw, d.eco2_raw, d.etoh_raw);
        }
        else
        {
            Serial.println("[SKIP] /prediction-raw/ — iaq_raw còn warmup (-1.0f)");
        }

        if (isValidFilt(&d))
        {
            ok_filt = sendSensorData(d.iaq_filt, d.tvoc_filt, d.eco2_filt, d.etoh_filt);
        }
        else
        {
            Serial.println("[SKIP] /sensors/ — iaq_filt còn warmup (-1.0f)");
        }

        if (isValidPred(&d))
        {
            ok_pred = sendPredictionData(d.iaq_pred, d.tvoc_pred, d.eco2_pred, d.etoh_pred);
        }
        else
        {
            Serial.println("[SKIP] /predictions/ — iaq_pred còn warmup (-1.0f)");
        }

        // Retry nếu request thất bại (không phải skip)
        if (!ok_raw || !ok_filt || !ok_pred)
        {
            Serial.println("[AUTH] Token có thể hết hạn, thử login lại...");
            if (loginToServer())
            {
                if (!ok_raw && isValidRaw(&d))
                    sendPredictionRawData(d.iaq_raw, d.tvoc_raw, d.eco2_raw, d.etoh_raw);
                if (!ok_filt && isValidFilt(&d))
                    sendSensorData(d.iaq_filt, d.tvoc_filt, d.eco2_filt, d.etoh_filt);
                if (!ok_pred && isValidPred(&d))
                    sendPredictionData(d.iaq_pred, d.tvoc_pred, d.eco2_pred, d.etoh_pred);
            }
        }
    }
}

// ═══════════════════════════════════════════════════
// HÀM HELPER: POST JSON
// ═══════════════════════════════════════════════════
bool postJson(const char *path, float iaq, float tvoc, float eco2, float etoh)
{
    if (accessToken.isEmpty())
        return false;

    String url = String(SERVER_URL) + path;
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.begin(client, url);
    http.addHeader("Content-Type", "application/json");
    http.addHeader("Authorization", "Bearer " + accessToken);

    StaticJsonDocument<256> doc;
    doc["iaq"] = iaq;
    doc["tvoc"] = tvoc;
    doc["eco2"] = eco2;
    doc["etoh"] = etoh;

    String body;
    serializeJson(doc, body);
    int code = http.POST(body);
    Serial.printf("[POST] %-22s → HTTP %d\n", path, code);
    http.end();
    return (code == 200 || code == 201);
}

// ═══════════════════════════════════════════════════
// 3 HÀM GỬI DỮ LIỆU
// ═══════════════════════════════════════════════════
bool sendSensorData(float iaq, float tvoc, float eco2, float etoh)
{
    return postJson("/sensors/", iaq, tvoc, eco2, etoh);
}

bool sendPredictionData(float iaq, float tvoc, float eco2, float etoh)
{
    return postJson("/predictions/", iaq, tvoc, eco2, etoh);
}

bool sendPredictionRawData(float iaq, float tvoc, float eco2, float etoh)
{
    return postJson("/prediction-raw/", iaq, tvoc, eco2, etoh);
}

// ═══════════════════════════════════════════════════
// WIFI & LOGIN
// ═══════════════════════════════════════════════════
void connectWiFi()
{
    Serial.printf("[WIFI] Kết nối tới %s", WIFI_SSID);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    int tries = 0;
    while (WiFi.status() != WL_CONNECTED && tries < 30)
    {
        delay(500);
        Serial.print(".");
        tries++;
    }
    if (WiFi.status() == WL_CONNECTED)
    {
        Serial.printf("\n[WIFI] OK! IP: %s\n", WiFi.localIP().toString().c_str());
    }
    else
    {
        Serial.println("\n[WIFI] Fail!");
    }
}

bool loginToServer()
{
    String url = String(SERVER_URL) + "/auth/login";
    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.begin(client, url);
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");

    String body = "username=" + String(LOGIN_EMAIL) + "&password=" + String(LOGIN_PASSWORD);
    int code = http.POST(body);

    if (code == 200)
    {
        StaticJsonDocument<512> doc;
        if (!deserializeJson(doc, http.getString()))
        {
            accessToken = doc["access_token"].as<String>();
            http.end();
            return true;
        }
    }
    http.end();
    return false;
}