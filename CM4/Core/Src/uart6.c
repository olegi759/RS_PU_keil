/*
 * uart6.c
 *
 *  Created on: 11 мар. 2025 г.
 *      Author: Rafael Boltachev
 */



#include "uart6.h"
#include <string.h>
#include <stdio.h>
//#include "mki.h"
#include "math_util.h"
#include "stm_util.h"
#include "dynbuf_util.h"
#include "str_util.h"
//#include "console.h"
#include "um.h"
#include "cm4core.h"
#include "setting.h"
#include "fault.h"
#include "fault_data.h"
#include "pd_data.h"
#include "common.h"
#include "console.h"

//#define DEBUG_UART6 		1
//#define DEBUG_UART6_CMD		UM_CMD_TEST_LINE


static dynamic_buf_t uart6_dyn_buf = DYNAMIC_BUF_STATIC_INIT(20 * 1024) ;

static uint8_t uart6_rx_buf[MAX_UART6_PACKET_RX_SIZE];
static uint8_t uart6_tx_buf[MAX_UART6_PACKET_TX_SIZE];

static uint8_t uart6_tick = 0;
static uint32_t uart6_send_tick = 0;


/* ---------------------------------------------------------------------------
   ДИАГНОСТИКА UART6 (ПД/УМ).

   Задача разделов 2-4 плана: снять метрики ДО переделки транспорта на
   неблокирующую передачу и тем же набором счётчиков проверить результат
   ПОСЛЕ, чтобы сравнение было честным.

   U6_LOG_LEVEL:
     0 - молчать (боевой режим);
     1 - строка U6 cnt и строка U6 loop раз в ~4 с;
     2 - плюс трасса кадров T6/R6 (hex-дамп) для отладки протокола.

   Строка U6 cnt (все поля накопительные, кроме отмеченных):
     tx    - вызовов uart6_transmit (заявок на передачу)
     dl    - из них с ожиданием паузы 50 мс (HAL_Delay внутри transmit)
     err   - HAL_UART_Transmit вернул не HAL_OK
     done  - прерываний по завершении передачи (HAL_UART6_TxCpltCallback)
     drop  - заявок потеряно в очереди передачи (появится на этапе 1)
     rx    - срабатываний приёма (HAL_UART6_RxEventCallback)
     ok    - кадров положено в приёмный буфер
     sh    - событий приёма короче 7 байт (отброшено)
     bad   - отброшено по несовпадению длины (is_correct_datalen)
     crc   - отброшено по CRC16 (uart6_rcv)
     ovf   - кадров не влезло в приёмный буфер (dynamic_buf_push)
     blk   - суммарное время внутри uart6_transmit, мкс
     blkmax- худший вызов uart6_transmit, мкс
     dly   - суммарное время в HAL_Delay, мкс

   Строка U6 loop:
     it    - итераций главного цикла за окно печати
     hz    - частота итераций
     maxus - худшая итерация за всё время, мкс
     o5/o10/o50 - итераций дольше 5/10/50 мс за всё время

   Почему это метрики: uart6_transmit вызывается из timers_on_50ms, то есть
   из главного цикла, и блокирует его на HAL_Delay + время передачи. Всё, что
   ждёт цикла (окно UART2, консоль, сеть, МКИ), стоит ровно столько же.
   --------------------------------------------------------------------------- */
#define U6_LOG_LEVEL		1
#define U6_TRACE			(U6_LOG_LEVEL >= 2)
#define U6_CYC_PER_US		(BASE_CM4_FREQUENCY / 1000000U)

typedef struct {
	volatile uint32_t tx;
	volatile uint32_t dl;
	volatile uint32_t err;
	volatile uint32_t done;
	volatile uint32_t drop;
	volatile uint32_t rx;
	volatile uint32_t ok;
	volatile uint32_t sh;
	volatile uint32_t bad;
	volatile uint32_t crc;
	volatile uint32_t ovf;
	volatile uint32_t blk;
	volatile uint32_t blkmax;
	volatile uint32_t dly;
} u6_stat_t;

static u6_stat_t u6_stat;

static BOOL u6_dwt_ready = FALSE;

/* DWT->CYCCNT: счётчик тактов ядра (240 МГц -> 4.17 нс). Тот же приём, что
   в console.c для LOGTEST, отдельной периферии не требует. */
static void u6_dwt_init(void)
{
	if (u6_dwt_ready) return;

	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	u6_dwt_ready = TRUE;
}

static uint32_t u6_us_since(uint32_t c0)
{
	return (DWT->CYCCNT - c0) / U6_CYC_PER_US;
}

static uint32_t u6_loop_prev = 0;
static volatile uint32_t u6_loop_it = 0;
static volatile uint32_t u6_loop_max_us = 0;
static volatile uint32_t u6_loop_o5 = 0;
static volatile uint32_t u6_loop_o10 = 0;
static volatile uint32_t u6_loop_o50 = 0;
static uint32_t u6_loop_last_it = 0;
static uint32_t u6_loop_last_tick = 0;

void uart6_loop_probe(void)
{
	uint32_t now, dt;

	u6_dwt_init();

	now = DWT->CYCCNT;
	if (u6_loop_prev == 0) {
		u6_loop_prev = now;
		u6_loop_last_tick = HAL_GetTick();
		return;
	}

	dt = (now - u6_loop_prev) / U6_CYC_PER_US;
	u6_loop_prev = now;

	u6_loop_it++;
	if (dt > u6_loop_max_us) u6_loop_max_us = dt;
	if (dt > 5000U) u6_loop_o5++;
	if (dt > 10000U) u6_loop_o10++;
	if (dt > 50000U) u6_loop_o50++;
}

static void u6_print_stat(void)
{
#if U6_LOG_LEVEL >= 1
	uint32_t now, it, diff_ms, hz;

	now = HAL_GetTick();
	it = u6_loop_it - u6_loop_last_it;
	u6_loop_last_it = u6_loop_it;
	diff_ms = now - u6_loop_last_tick;
	u6_loop_last_tick = now;
	hz = diff_ms ? (it * 1000U) / diff_ms : 0;

	ulog_fmt(CONM"U6 cnt tx=%lu dl=%lu err=%lu done=%lu drop=%lu rx=%lu ok=%lu sh=%lu bad=%lu crc=%lu ovf=%lu blk=%lu blkmax=%lu dly=%lu"CRLF,
			(unsigned long)u6_stat.tx, (unsigned long)u6_stat.dl,
			(unsigned long)u6_stat.err, (unsigned long)u6_stat.done,
			(unsigned long)u6_stat.drop, (unsigned long)u6_stat.rx,
			(unsigned long)u6_stat.ok, (unsigned long)u6_stat.sh,
			(unsigned long)u6_stat.bad, (unsigned long)u6_stat.crc,
			(unsigned long)u6_stat.ovf, (unsigned long)u6_stat.blk,
			(unsigned long)u6_stat.blkmax, (unsigned long)u6_stat.dly);

	ulog_fmt(CONM"U6 loop it=%lu hz=%lu maxus=%lu o5=%lu o10=%lu o50=%lu"CRLF,
			(unsigned long)it, (unsigned long)hz,
			(unsigned long)u6_loop_max_us, (unsigned long)u6_loop_o5,
			(unsigned long)u6_loop_o10, (unsigned long)u6_loop_o50);
#endif /* U6_LOG_LEVEL >= 1 */
}


void uart6_set_mux(uart6_mux_t mux)
{
	PIN_CLR(UART_SAD_A0);
	PIN_CLR(UART_SAD_A1);
	PIN_CLR(UART_SAD_A2);
	switch (mux) {
		case UART6_MUX_EXT_AMP:
			break;
		case UART6_MUX_P1C:
			PIN_SET(UART_SAD_A0);
			break;
		case UART6_MUX_P2C:
			PIN_SET(UART_SAD_A1);
			break;
		case UART6_MUX_TMP:
			PIN_SET(UART_SAD_A0);
			PIN_SET(UART_SAD_A1);
			break;
	}

}

uart6_mux_t uart6_get_mux(void)
{
	uint8_t a0, a1;

	a0 = PIN_ISSET(UART_SAD_A0);
	a1 = PIN_ISSET(UART_SAD_A1);
	if (a0 & a1) return UART6_MUX_TMP;
	else if (a1) return UART6_MUX_P2C;
	else if (a0) return UART6_MUX_P1C;
	else return UART6_MUX_EXT_AMP;
}

void HAL_UART6_TxCpltCallback(void)
{
	u6_stat.done++;

	PIN_CLR(UART_SAD_EN);

	HAL_UARTEx_ReceiveToIdle_IT(&huart6, uart6_rx_buf, sizeof(uart6_rx_buf));
}

void HAL_UART6_RxEventCallback(uint16_t Size)
{
	u6_stat.rx++;

	if (Size < 7) {
		u6_stat.sh++;
		return;
	}
	if (!is_correct_datalen(uart6_rx_buf, Size)) {
		u6_stat.bad++;
		return;
	}

	uart6_rx_buf[Size] = uart6_get_mux();

	uart6_dyn_buf.busy = TRUE;
	if (dynamic_buf_push(&uart6_dyn_buf, uart6_rx_buf, Size + 1)) u6_stat.ok++;
	else u6_stat.ovf++;
	uart6_dyn_buf.busy = FALSE;
}



void uart6_transmit(uart6_mux_t mux, uint8_t * packet, uint16_t packet_len)
{
	uint32_t diff;
	uint32_t c0, d0, us;
	HAL_StatusTypeDef st;



	if (!packet || !packet_len) return;

	u6_dwt_init();
	c0 = DWT->CYCCNT;
	u6_stat.tx++;

	diff = HAL_DiffTick(uart6_send_tick);
	if (diff < 50) {
		u6_stat.dl++;
		d0 = DWT->CYCCNT;
		HAL_Delay(50 - diff);
		u6_stat.dly += u6_us_since(d0);
	}
	HAL_UART_AbortReceive_IT(&huart6);
	//HAL_UART_AbortTransmit_IT(&huart6);


	uart6_set_mux(mux);

	memcpy(uart6_tx_buf, packet, packet_len);

	PIN_SET(UART_SAD_EN); //DE(tx) - active high, RE(rx) - active low
	st = HAL_UART_Transmit(&huart6, uart6_tx_buf, packet_len, HAL_MAX_DELAY);
	if (st != HAL_OK) u6_stat.err++;
	//HAL_UART_Transmit_IT(&huart6, uart6_tx_buf, packet_len);
	PIN_CLR(UART_SAD_EN);

	uart6_send_tick = HAL_GetTick();
	HAL_UARTEx_ReceiveToIdle_IT(&huart6, uart6_rx_buf, sizeof(uart6_rx_buf));

	us = u6_us_since(c0);
	u6_stat.blk += us;
	if (us > u6_stat.blkmax) u6_stat.blkmax = us;

#if U6_TRACE
	ulog_fmt(CONM"T6(%d %d) ", (int)mux, (int)packet_len);
	ulogmem(packet, packet_len, FALSE);
	ulog(CRLF);
#endif

#ifdef DEBUG_UART6

#ifdef DEBUG_UART6_CMD
	if (packet[4] == DEBUG_UART6_CMD) {
#endif

		ulog_fmt(CONM"t6(%d %d) ", mux, packet_len);
		ulogmem(packet, packet_len, FALSE);
		ulog(CRLF);

#ifdef DEBUG_UART6_CMD
	}
#endif

#endif

}



void uart6_transmit_piv(uart6_mux_t mux, uint8_t daddr, uint8_t saddr, uint8_t cmd, uint8_t * cmd_data, uint16_t cmd_data_len)
{
	uint16_t len;
	uint8_t buf[MAX_PACKET_SIZE];

	len = create_piv_packet_cmd(buf, daddr, saddr, cmd, cmd_data, cmd_data_len);
	uart6_transmit(mux, buf, len);
}


//время когда пришли данные с ПД
static uint32_t mux_pd_rcv_tick[4][3]= {0};
static uint8_t pd_send_addr = 1;
static uart6_mux_t mux_pd_snd_query = UART6_MUX_P1C;


void uart6_rcv(uint8_t mux, uint8_t * packet, uint16_t packet_len)
{
	//uint16_t scrc, rcrc;


#ifdef DEBUG_UART6

#ifdef DEBUG_UART6_CMD
	if (packet[4] == DEBUG_UART6_CMD) {
#endif

		ulog_fmt(CONM"r6(%d %d) " , mux,  packet_len);
		ulogmem(packet, packet_len, FALSE);
		ulog(CRLF);

#ifdef DEBUG_UART6_CMD
	}
#endif
#endif
	//scrc = Crc16(data, data_len - 2);
	//rcrc = (data[data_len - 2] << 8) | data[data_len - 1] ;
	//if (scrc != rcrc) return;

	//if (packet_len < 7) return;
	if (!is_correct_crc16(packet, packet_len)) {
		u6_stat.crc++;
		return;
	}

#if U6_TRACE
	ulog_fmt(CONM"R6(%d %d) ", (int)mux, (int)packet_len);
	ulogmem(packet, packet_len, FALSE);
	ulog(CRLF);
#endif

	switch (mux) {
		case UART6_MUX_P1C:
			//pd_rcv(UART6_MUX_P1C, packet, packet_len);
			cm4core_pd_rcv(packet, packet_len);
			mux_pd_rcv_tick[UART6_MUX_P1C][packet[1]] = HAL_GetTick();
		break;
		case UART6_MUX_EXT_AMP:
			um_rcv(packet, packet_len);
		break;
		case UART6_MUX_P2C:
			//pd_rcv(UART6_MUX_P2C, packet, packet_len);
			cm4core_pd_rcv(packet, packet_len);
			mux_pd_rcv_tick[UART6_MUX_P2C][packet[1]] = HAL_GetTick();
		break;
		case UART6_MUX_TMP:
		break;
		default: break;
	}


}

void uart6_transmit_to_pd_nomux(uint8_t * packet, uint16_t packet_len)
{
	uint32_t diff1, diff2;
	uart6_mux_t mux;


	diff1 = HAL_DiffTick(mux_pd_rcv_tick[UART6_MUX_P1C][packet[0]]);
	diff2 = HAL_DiffTick(mux_pd_rcv_tick[UART6_MUX_P2C][packet[0]]);


	mux = (diff2 < diff1 ? UART6_MUX_P2C : UART6_MUX_P1C);
	uart6_transmit(mux, packet, packet_len);
}

void uart6_task_data(void)
{
	uint8_t buf[MAX_UART6_PACKET_TX_SIZE];
	size_t len;

	if (dynamic_buf_pop(&uart6_dyn_buf, buf, sizeof(buf), &len)) {
		uart6_rcv(buf[len - 1], buf, len - 1);
	}
}


void uart6_task_rx(void)
{
	if (DYNAMIC_BUF_IS_EMPTY(uart6_dyn_buf)) return;
	if (DYNAMIC_BUF_GET_BUSY(uart6_dyn_buf)) return;
	uart6_task_data();
}


void pd_asnd_query(void)
{


	switch (setting.pd_count) {
		case 0: return;
		case 1: //ПД1
			pd_send_addr = 1;
			mux_pd_snd_query = (mux_pd_snd_query == UART6_MUX_P1C ? UART6_MUX_P2C : UART6_MUX_P1C);
		break;
		case 2: //ПД2
			pd_send_addr = 2;
			mux_pd_snd_query = (mux_pd_snd_query == UART6_MUX_P1C ? UART6_MUX_P2C : UART6_MUX_P1C);
		break;
		case 3: //ПД1 и ПД2
			if (pd_send_addr == 2) {
				pd_send_addr = 1;
				mux_pd_snd_query = (mux_pd_snd_query == UART6_MUX_P1C ? UART6_MUX_P2C : UART6_MUX_P1C);
			}
			else {
				pd_send_addr = 2;
				//mux_pd_snd_query = (mux_pd_snd_query == UART6_MUX_P1C ? UART6_MUX_P2C : UART6_MUX_P1C);
			}

		break;
	}


	BOOL t1, t2;

	t1 = (HAL_DiffTick(mux_pd_rcv_tick[UART6_MUX_P1C][pd_send_addr]) > 80000);
	t2 = (HAL_DiffTick(mux_pd_rcv_tick[UART6_MUX_P2C][pd_send_addr]) > 80000);


	if (t1 && t2) {
		fault_set(FAULT_PD_CON_1 + (pd_send_addr - 1));
		fault_set(FAULT_PD_RING);
	}
	else if (t1 && !t2) {
		fault_set(FAULT_PD_RING);
	}
	else if (!t1 && t2) {
		fault_set(FAULT_PD_RING);
	}
	else {
		fault_unset(FAULT_PD_RING);
	}

	uart6_transmit_piv(mux_pd_snd_query, pd_send_addr, setting.uart_local_addr, PD_CMD_QUERY, NULL, 0);
}

//раз в 50 мс
void uart6_task_tx(void)
{


	if (uart6_tick < 80) uart6_tick++;
	else {
		uart6_tick = 0;
		return;
	}

	if (uart6_tick == 80) { //4 сек
		u6_print_stat();
		um_snd_query();
	}
	else if ((uart6_tick & 0x07) == 0x07) { //400 млс
		pd_asnd_query();
	}


}
