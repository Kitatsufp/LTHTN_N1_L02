/*
 * rtc.h
 *
 * Note: rtc.c now requires FreeRTOS headers (for vTaskDelay).
 *       Ensure FreeRTOS.h and task.h are on the include path.
 */

#ifndef RTC_H_
#define RTC_H_

#include "app_data.h"
#include "hal_data.h"

/*
 * Initialize the RTC hardware.
 *
 * Count source : LOCO (RCR4.RCKSEL = 1)
 * Count mode   : Calendar (RCR2.CNTMD = 0)
 * Hour mode    : 24-hour  (RCR2.HR24  = 1)
 *
 * Must be called from a FreeRTOS task context (scheduler running).
 */
void rtc_init_hardware(uint16_t y, uint8_t mon, uint8_t d, uint8_t h, uint8_t m, uint8_t s);

/*
 * Read the current time from the RTC into a SystemData_t struct.
 *
 * Uses a carry-safe double-second guard (UM Section 23.3.5).
 * The function retries automatically if a second boundary is crossed
 * during the read, ensuring a consistent timestamp.
 */
void rtc_get_system_data_time(SystemData_t *data_ptr);

#endif /* RTC_H_ */
