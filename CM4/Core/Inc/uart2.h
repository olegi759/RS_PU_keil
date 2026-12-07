
/*
 * uart2.h
 *
 *  Created on: 11 мар. 2025 г.
 *      Author: Rafael Boltachev
 */

#ifndef CORE_INC_UART2_H_
#define CORE_INC_UART2_H_

#include "main.h"

#define MAX_UART2_PACKET_SIZE	100

/* Приём USART2:
   1 - через DMA (постоянный приём, без AbortReceive);
   0 - через прерывания (старый путь, полный откат).
   Переключатель общий для uart2.c и stm32h7xx_hal_msp.c. */
#define U2_RX_DMA				1

/* Передача USART2 через DMA (DMA2_Stream5). 0 - вернуть передачу на
   прерывания, если с DMA что-то пойдёт не так. */
#define U2_TX_DMA				1

/* Приём неисправен дольше этого времени - принудительный перезапуск.
   После ошибки линии сторож не ждёт этот таймаут: см. uart2_error_cb(). */
#define U2_RX_WD_MS				100U

typedef enum {
	UART2_MUX_EXT1 = 0, // МКИ
	UART2_MUX_EXT2,     // МК1 
	UART2_MUX_EXT3,     // МКК2
	UART2_MUX_EXT4      // МУП
} uart2_mux_t;

#define UART2_MUX_MKI		UART2_MUX_EXT1
#define UART2_MUX_MKKL_1	UART2_MUX_EXT2
#define UART2_MUX_MKKL_2	UART2_MUX_EXT3
#define UART2_MUX_MUP		UART2_MUX_EXT4



void uart2_set_mux(uart2_mux_t mux);
uart2_mux_t uart2_get_mux(void);
void uart2_transmit(uart2_mux_t mux, uint16_t * packet, uint16_t packet_len);
void uart2_pause(uint16_t ms);
void uart2_task_rx(void);
void uart2_task_tx(void);
void uart2_rx_start(void);
void uart2_rx_watchdog(void);
void uart2_tx_poll(void);
void uart2_tx_cplt(void);
void uart2_error_cb(void);
void HAL_UART2_RxEventCallback(uint16_t Size);
//uint16_t * uart2_get_tx_buf(void);

#endif /* CORE_INC_UART2_H_ */
