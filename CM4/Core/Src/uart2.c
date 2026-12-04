/*
 * uart2.c
 *
 *  Created on: 11 мар. 2025 г.
 *      Author: Rafael Boltachev
 */

#include "uart2.h"
#include "stm32h7xx_hal_uart.h"
#include <string.h>
#include <stdio.h>
#include "mki.h"
#include "math_util.h"
#include "stm_util.h"
#include "str_util.h"
#include "console.h"
#include "common.h"
#include "mup.h"
#include "mkk.h"
#include "setting.h"
#include "str_util.h"
#include "mkk_data.h"



//#define DEBUG_UART2	1
//#define DEBUG_UART2_CMD_ONLY		  MKI_CMD_SMALL_LEDS

/* Очередь принятых кадров: статическое кольцо слотов.
   В прерывании нет ни malloc, ни обхода списка - только копирование в слот.
   Голову пишет только прерывание, хвост - только главный цикл.

   Глубина выбрана по худшему наблюдённому всплеску: во время инициализации
   (главный цикл ещё не разбирает очередь) приходит ~20 кадров подряд, а на
   нажатиях клавиш - до 13 за один проход. 8 слотов переполнялись, терялись
   ответы с версиями МКК/МКИ. */
#define U2_Q_SLOTS		32

typedef struct {
	uint16_t mux;
	uint16_t len;
	uint16_t data[MAX_UART2_PACKET_SIZE];
} u2_qslot_t;

static u2_qslot_t u2_q[U2_Q_SLOTS];
static volatile uint8_t  u2_q_head = 0;
static volatile uint8_t  u2_q_tail = 0;
static volatile uint32_t u2_q_drop = 0;			// кадров не влезло в очередь

static uint16_t uart2_rx_buf[MAX_UART2_PACKET_SIZE];
static uint16_t uart2_tx_buf[MAX_UART2_PACKET_SIZE];
//static uint8_t uart2_tx_buf_index = 0;

static uint32_t uart2_tick = 10;

static uint32_t uart2_send_tick = 0;

/* --- счётчики приёма (диагностика, печатаются раз в 10 с) ----------------- */
static volatile uint32_t u2_rx_evt_cnt = 0;		// вызовов HAL_UART2_RxEventCallback
static volatile uint32_t u2_rcv_cnt = 0;		// кадров дошло до uart2_rcv
static volatile uint32_t u2_err_cnt = 0;		// ошибок линии (ErrorCallback)
static volatile uint32_t u2_start_ok = 0;		// успешных взводов приёма
static volatile uint32_t u2_start_busy = 0;		// взвод вернул HAL_BUSY
static volatile uint32_t u2_start_err = 0;		// взвод вернул HAL_ERROR
static volatile uint32_t u2_stuck_cnt = 0;		// взвод не удался, а RxState не READY
static volatile uint32_t u2_last_st = 0;		// последний статус взвода
static BOOL u2_start_failed = FALSE;			// последний взвод не удался
static uint32_t u2_start_fail_tick = 0;			// когда был последний неудачный взвод
static volatile uint32_t u2_wd_cnt = 0;			// срабатываний сторожевого таймера приёма
static volatile uint32_t u2_rx_healthy_tick = 0;	// когда приём последний раз был исправен

#if U2_RX_DMA
extern DMA_HandleTypeDef hdma_usart2_rx;
#endif

static void u2_print_stat(void);


/* ---------------------------------------------------------------------------
   Трассировка кадров UART2 — для сравнения сборок "до/после" по логу.

   Вывод идёт в неблокирующее кольцо софт-UART (2048 байт, разбирается в
   прерывании TIM7), поэтому на тайминги транспорта трасса не влияет.

   Формат строки:
     R2 <seq> <mux> <len> <crc16>     принятый кадр
     T2 <seq> <mux> <len> <crc16>     переданный кадр (U2_TRACE_TX)

   mux: 0 = МКИ, 1 = МКК1, 2 = МКК2, 3 = МУП
   crc16 - CRC-16/CCITT по младшим 8 битам слов кадра (для отпечатка).

   U2_TRACE_FULL = 1 добавляет hex-дамп всех 9-битных слов кадра.
   --------------------------------------------------------------------------- */
#define U2_TRACE			1
#define U2_TRACE_TX			0
#define U2_TRACE_FULL		0

#if U2_TRACE
static uint16_t u2_trace_seq = 0;

static uint16_t u2_trace_crc(const uint16_t * pkt, uint16_t len)
{
	static uint8_t bytes[MAX_UART2_PACKET_SIZE];
	uint16_t i;

	if (len > MAX_UART2_PACKET_SIZE) len = MAX_UART2_PACKET_SIZE;

	for (i = 0; i < len; i++) bytes[i] = (uint8_t)(pkt[i] & 0xFF);

	return Crc16(bytes, len);
}

#if U2_TRACE_FULL
static void u2_trace_hex(char * out, const uint16_t * pkt, uint16_t len)
{
	static const char hex_digit[] = "0123456789ABCDEF";
	uint16_t i, n = 0;

	if (len > MAX_UART2_PACKET_SIZE) len = MAX_UART2_PACKET_SIZE;

	for (i = 0; i < len; i++) {
		out[n++] = hex_digit[(pkt[i] >> 8) & 0x01];
		out[n++] = hex_digit[(pkt[i] >> 4) & 0x0F];
		out[n++] = hex_digit[pkt[i] & 0x0F];
		out[n++] = ' ';
	}

	out[n] = '\0';
}
#endif

static void u2_trace(char dir, uint8_t mux, const uint16_t * pkt, uint16_t len)
{
	uint16_t crc;

	if ((pkt == NULL) || (len == 0)) return;

	crc = u2_trace_crc(pkt, len);

	u2_trace_seq++;
	if (u2_trace_seq == 0) u2_trace_seq = 1;

#if U2_TRACE_FULL
	{
		static char hex[MAX_UART2_PACKET_SIZE * 4 + 1];

		u2_trace_hex(hex, pkt, len);

		ulog_fmt("%c2 %u %u %u %04X %s" CRLF, dir,
				(unsigned int)u2_trace_seq, (unsigned int)mux,
				(unsigned int)len, (unsigned int)crc, hex);
	}
#else
	ulog_fmt("%c2 %u %u %u %04X" CRLF, dir,
			(unsigned int)u2_trace_seq, (unsigned int)mux,
			(unsigned int)len, (unsigned int)crc);
#endif
}
#endif /* U2_TRACE */


/*
uint16_t * uart2_get_tx_buf(void)
{
	uart2_tx_buf_index = !uart2_tx_buf_index;
	return uart2_tx_buf[uart2_tx_buf_index];
}
*/

void uart2_set_mux(uart2_mux_t mux)
{
	PIN_CLR(UART_S_A0);
	PIN_CLR(UART_S_A1);
	PIN_CLR(UART_S_A2);
	switch (mux) {
		case UART2_MUX_EXT1:
			break;
		case UART2_MUX_EXT2:
			PIN_SET(UART_S_A0);
			break;
		case UART2_MUX_EXT3:
			PIN_SET(UART_S_A1);
			break;
		case UART2_MUX_EXT4:
			PIN_SET(UART_S_A0);
			PIN_SET(UART_S_A1);
			break;
	}
}

uart2_mux_t uart2_get_mux(void)
{
	uint8_t a0, a1;

	a0 = PIN_ISSET(UART_S_A0);
	a1 = PIN_ISSET(UART_S_A1);
	if (a0 & a1) return UART2_MUX_EXT4;
	else if (a1) return UART2_MUX_EXT3;
	else if (a0) return UART2_MUX_EXT2;
	else return UART2_MUX_EXT1;
}


void HAL_UART2_RxEventCallback(uint16_t Size)
{
	uint8_t next;

	u2_rx_evt_cnt++;

	if (Size == 0) {
		uart2_rx_start();
		return;
	}

	if (Size >= MAX_UART2_PACKET_SIZE) Size = MAX_UART2_PACKET_SIZE - 1;

	next = (uint8_t)((u2_q_head + 1U) % U2_Q_SLOTS);

	if (next != u2_q_tail) {
		u2_q[u2_q_head].mux = (uint16_t)uart2_get_mux();
		u2_q[u2_q_head].len = Size;
		memcpy(u2_q[u2_q_head].data, uart2_rx_buf, Size * 2);
		u2_q_head = next;
	}
	else {
		u2_q_drop++;		/* очередь полна - кадр отброшен */
	}

	uart2_rx_start();	// перевзвод приёма на следующий кадр
}


// Взвести приём. Вызывается один раз на старте, затем из колбэка приёма
// и из главного цикла как восстановление после ошибок линии.
// Если приём уже идёт (RxState != READY), вызов ничего не делает.
void uart2_rx_start(void)
{
	HAL_StatusTypeDef st;
	static BOOL first = TRUE;

	if (first) {
		first = FALSE;
		u2_print_stat();		// строка конфигурации сразу после старта
	}

	if (huart2.RxState != HAL_UART_STATE_READY) return;

	/* После неудачного взвода не дёргаем HAL каждый проход главного цикла:
	   иначе получаются миллионы попыток в секунду и главный цикл встаёт. */
	if (u2_start_failed && (HAL_DiffTick(u2_start_fail_tick) < 100U)) return;

#if U2_RX_DMA
	st = HAL_UARTEx_ReceiveToIdle_DMA(&huart2, (uint8_t *)uart2_rx_buf, MAX_UART2_PACKET_SIZE - 1);
#else
	st = HAL_UARTEx_ReceiveToIdle_IT(&huart2, (uint8_t *)uart2_rx_buf, MAX_UART2_PACKET_SIZE - 1);
#endif

	u2_last_st = (uint32_t)st;

	if (st == HAL_OK) {
		u2_start_ok++;
		u2_start_failed = FALSE;
	}
	else {
		if (st == HAL_BUSY) u2_start_busy++;
		else u2_start_err++;

		u2_start_failed = TRUE;
		u2_start_fail_tick = HAL_GetTick();
	}

	if ((st != HAL_OK) && (huart2.RxState != HAL_UART_STATE_READY)) u2_stuck_cnt++;
}


/* Приём в рабочем состоянии? Проверяем не только софтовое состояние HAL,
   но и железо: иначе залипший RxState=BUSY_RX выглядит как норма. */
static BOOL u2_rx_is_healthy(void)
{
	if (huart2.RxState != HAL_UART_STATE_BUSY_RX) return FALSE;

#if U2_RX_DMA
	if (READ_BIT(USART2->CR3, USART_CR3_DMAR) == 0U) return FALSE;
	if ((DMA2_Stream4->CR & DMA_SxCR_EN) == 0U) return FALSE;
#else
	if (READ_BIT(USART2->CR1, USART_CR1_RXNEIE_RXFNEIE) == 0U) return FALSE;
#endif

	return TRUE;
}


/* Сторож приёма USART2. Вызывается из главного цикла.
   Норма: приём взведён (BUSY_RX + DMAR + поток включён) - просто отмечаем время.
   Если приём неисправен дольше U2_RX_WD_MS, принудительно сбрасываем HAL и
   взводим заново. Это единственный путь восстановления после залипания
   (колбэков в таком состоянии уже не будет). */
void uart2_rx_watchdog(void)
{
	if (u2_rx_is_healthy()) {
		u2_rx_healthy_tick = HAL_GetTick();
		return;
	}

	if (HAL_DiffTick(u2_rx_healthy_tick) < U2_RX_WD_MS) return;

	u2_wd_cnt++;

	(void)HAL_UART_AbortReceive(&huart2);
#if U2_RX_DMA
	(void)HAL_DMA_Abort(&hdma_usart2_rx);
#endif

	/* Снимаем возможное залипание состояния HAL: без этого повторный взвод
	   не пройдёт, а приём останется мёртвым до перезагрузки. */
	huart2.RxState = HAL_UART_STATE_READY;
	huart2.ReceptionType = HAL_UART_RECEPTION_STANDARD;
	huart2.ErrorCode = HAL_UART_ERROR_NONE;

	u2_start_failed = FALSE;	/* сторож не должен упираться в тормоз повторов */
	uart2_rx_start();

	u2_rx_healthy_tick = HAL_GetTick();
}





void uart2_transmit(uart2_mux_t mux, uint16_t * packet, uint16_t packet_len)
{
	uint32_t diff;


	if (!packet || !packet_len) return;

#if U2_TRACE && U2_TRACE_TX
	u2_trace('T', (uint8_t)mux, packet, packet_len);
#endif

	diff = HAL_DiffTick(uart2_send_tick);
	if (diff < 50) {
		HAL_Delay(50 - diff);
	}
#if U2_RX_DMA
	HAL_UART_AbortTransmit_IT(&huart2);
#else
	HAL_UART_AbortReceive_IT(&huart2);
	HAL_UART_AbortTransmit_IT(&huart2);
#endif

	uart2_set_mux(mux);


	memcpy(uart2_tx_buf, packet, packet_len * 2);
	//HAL_UART_Transmit(&huart2, (uint8_t *)uart2_tx_buf, packet_len, HAL_MAX_DELAY);
	HAL_UART_Transmit_IT(&huart2, (uint8_t *)uart2_tx_buf, packet_len);

	uart2_send_tick = HAL_GetTick();

#if U2_RX_DMA
	// Приём не перевзводится: он постоянно вооружён на DMA и перевзводится
	// из HAL_UART2_RxEventCallback после каждого кадра.
#else
	uart2_rx_start();	// старый путь: приём перевзводится после отправки
#endif


#ifdef DEBUG_UART2


#ifdef DEBUG_UART2_CMD_ONLY
	if (packet[0] == (0x100 | DEBUG_UART2_CMD_ONLY)) {
#endif
		ulog_fmt(CONM"t2(%d %d) ", mux, packet_len);
		ulogmem(packet, packet_len, TRUE);
		ulog(CRLF);


#ifdef DEBUG_UART2_CMD_ONLY
	}
#endif

#endif
}




void uart2_rcv(uint16_t mux, uint16_t * packet, uint16_t packet_len)
{
	u2_rcv_cnt++;

#if U2_TRACE
	u2_trace('R', (uint8_t)mux, packet, packet_len);
#endif

#ifdef DEBUG_UART2

#ifdef DEBUG_UART2_CMD_ONLY
	if (packet[0] == (0x100 | DEBUG_UART2_CMD_ONLY)) {
#endif

		ulog_fmt(CONM"r2(%d %d) ", mux, packet_len);
		ulogmem(packet, packet_len, TRUE);
		ulog(CRLF);

#ifdef DEBUG_UART2_CMD_ONLY
	}
#endif

#endif

	switch (mux) {
		case UART2_MUX_MKI:
			mki_rcv(packet, packet_len);
		break;
		case UART2_MUX_MKKL_1:
			mkk_rcv(UART2_MUX_MKKL_1, packet, packet_len);
		break;
		case UART2_MUX_MKKL_2:
			mkk_rcv(UART2_MUX_MKKL_2, packet, packet_len);
		break;
		case UART2_MUX_MUP:
			 mup_rcv(packet, packet_len);
		break;
		default: break;
	}
}

void uart2_task_data(void)
{
	while (u2_q_tail != u2_q_head) {
		uart2_rcv(u2_q[u2_q_tail].mux, u2_q[u2_q_tail].data, u2_q[u2_q_tail].len);
		u2_q_tail = (uint8_t)((u2_q_tail + 1U) % U2_Q_SLOTS);
	}
}


void uart2_task_rx(void)
{
	uart2_task_data();
}

/*
static uint32_t uart2_mup_tick = 30;
static uint32_t uart2_mkk_tick = 60;
static BOOL uart2_mkk_send2 = FALSE;

//раз в 50 мс
void uart2_task_tx(void)
{

	if (uart2_tick < 20) {
		uart2_tick++;
		if (mki_int_p) {
			mki_send_key();
		}
		return;
	}
	uart2_tick = 0;

	//1 сек

	if (uart2_mup_tick < 60) { //60 сек
		uart2_mup_tick++;
	} else {
		uart2_mup_tick = 0;
		mup_send_query();
		return;
	}


	if ( uart2_mkk_tick < setting.control_time_sec) {
		 uart2_mkk_tick++;
	} else {
		uart2_mkk_tick = 0;
		if (uart2_mkk_send2) {
			if (setting.lines_count > 12) mkk_send_insig_lin(UART2_MUX_MKKL_2);
			else mkk_send_insig_lin(UART2_MUX_MKKL_1);
		} else {
			mkk_send_insig_lin(UART2_MUX_MKKL_1);
		}
		uart2_mkk_send2 = !uart2_mkk_send2;
		return;
	}
}

*/


/* Диагностика приёма: печатается раз в 10 с вместе с опросом МУП. */
static void u2_print_stat(void)
{
	uint16_t ndtr = 0;
	uint32_t dma_en = 0;
	uint32_t dma_lisr = 0;

#if U2_RX_DMA
	ndtr = (uint16_t)DMA2_Stream4->NDTR;
	dma_en = ((DMA2_Stream4->CR & DMA_SxCR_EN) != 0U) ? 1U : 0U;
	dma_lisr = DMA2->HISR & 0x3FU;		/* флаги потока 4: FE/DME/TE/HT/TC */
#endif

	ulog_fmt(CONM"U2 cfg dma=%d tr=%d arm=%d dm=%d en=%lu ndtr=%u lisr=%02lX ec=%lu"CRLF,
			U2_RX_DMA, U2_TRACE,
			(huart2.RxState == HAL_UART_STATE_BUSY_RX) ? 1 : 0,
			(READ_BIT(USART2->CR3, USART_CR3_DMAR) != 0U) ? 1 : 0,
			(unsigned long)dma_en, (unsigned int)ndtr,
			(unsigned long)dma_lisr, (unsigned long)huart2.ErrorCode);

	ulog_fmt(CONM"U2 cnt rx=%lu rcv=%lu err=%lu push=%lu ok=%lu b=%lu se=%lu stuck=%lu st=%lu wd=%lu"CRLF,
			(unsigned long)u2_rx_evt_cnt, (unsigned long)u2_rcv_cnt,
			(unsigned long)u2_err_cnt, (unsigned long)u2_q_drop,
			(unsigned long)u2_start_ok, (unsigned long)u2_start_busy,
			(unsigned long)u2_start_err, (unsigned long)u2_stuck_cnt,
			(unsigned long)u2_last_st, (unsigned long)u2_wd_cnt);
}

void uart2_error_cb(void)
{
	u2_err_cnt++;

	/* После ошибки линии приём уже мёртв, а колбэков больше не будет.
	   Сдвигаем метку здоровья в прошлое: сторож перезапустит приём на
	   ближайшем проходе главного цикла, а не через U2_RX_WD_MS. */
	u2_rx_healthy_tick = HAL_GetTick() - U2_RX_WD_MS;
}


//раз в 50 мс
void uart2_task_tx(void)
{


	if (uart2_tick < 198) uart2_tick++;
	else {
		uart2_tick = 0;
		return;
	}

	if (mki_int_p) {

		if (uart2_tick & 0x01) {
			mki_send_key(); //раз в 100 мс
			return;
		}
	}



	if (uart2_tick == 198) { //10 сек МУП
		//ulog("Send MUP"CRLF);
		u2_print_stat();
		mup_send_query();
	}
	else if ((uart2_tick == 40) ||  (uart2_tick == 120)) { //МКК 1
	//else if (uart2_tick == 60) { //МКК 1
		mkk_send_insig_lin(UART2_MUX_MKKL_1);
	}
	else if ((uart2_tick == 80) || (uart2_tick  == 160)) { //МКК 2
	//else if (uart2_tick == 130) { //МКК 2
		if (setting.lines_count > 12) mkk_send_insig_lin(UART2_MUX_MKKL_2);
	}

}

