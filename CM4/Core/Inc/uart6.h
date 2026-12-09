/*
 * uart6.h
 *
 *  Created on: 11 мар. 2025 г.
 *      Author: Rafael Boltachev
 */

#ifndef CORE_INC_UART6_H_
#define CORE_INC_UART6_H_

#include "main.h"


typedef enum {
	UART6_MUX_EXT_AMP = 0,
	UART6_MUX_P1C,
	UART6_MUX_P2C,
	UART6_MUX_TMP
} uart6_mux_t;


#define MAX_UART6_PACKET_TX_SIZE 	400
#define MAX_UART6_PACKET_RX_SIZE 	200

/* Приём USART6 на кольцевом DMA (DMA2_Stream3, cyclic) вместо прерываний:
   0 - вернуться на приём по прерываниям (ReceiveToIdle_IT). */
#define U6_RX_DMA					1

/* Передача USART6 через DMA2_Stream7 (normal): 0 - передача по прерываниям. */
#define U6_TX_DMA					1

void uart6_set_mux(uart6_mux_t mux);
uart6_mux_t uart6_get_mux(void);
//void uart6_transmit(uart6_mux_t mux, uint8_t * data, uint16_t data_len);
void uart6_transmit_piv(uart6_mux_t mux, uint8_t daddr, uint8_t saddr, uint8_t cmd, uint8_t * cmd_data, uint16_t cmd_data_len);
void uart6_task_rx(void);
void uart6_task_tx(void);

/* Неблокирующая передача: заявки копятся в статической очереди (uart6_transmit),
   отправляет их главный цикл через uart6_tx_poll(). */
void uart6_tx_poll(void);
void uart6_error_cb(void);

/* Постоянный приём: взводится один раз на старте, затем сам себя перевзводит
   в колбэке приёма; сторож восстанавливает приём после ошибок линии. */
void uart6_rx_start(void);
void uart6_rx_watchdog(void);

/* Диагностика транспорта USART6: вызывать первой строкой главного цикла.
   Считает время итераций цикла (DWT->CYCCNT) и печатает метрики в U6 cnt. */
void uart6_loop_probe(void);
void uart6_led_paint_mark(void);

void HAL_UART6_RxEventCallback(uint16_t Size);
void HAL_UART6_TxCpltCallback(void);
//uint8_t * uart6_get_tx_buf(void);
void uart6_transmit_to_pd_nomux(uint8_t * packet, uint16_t packet_len);


#endif /* CORE_INC_UART6_H_ */
