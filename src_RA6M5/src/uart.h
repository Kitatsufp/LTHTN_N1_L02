

#ifndef UART_H_
#define UART_H_
#include "app_data.h"
#include "hal_data.h"
#include "FreeRTOS.h"
#include "task.h"
#include "semphr.h"

void uart3_init(void);
void uart3_send_packet(SystemData_t *pkt);
bool uart3_wait_ack(uint32_t timeout_ms);
bool uart3_check_connection(void);

#endif /* UART_H_ */
