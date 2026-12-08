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

/* ---- приём: очередь принятых кадров -------------------------------------
   Статическое кольцо слотов. В прерывании нет ни malloc, ни обхода списка -
   только копирование в слот. Голову пишет только прерывание, хвост - только
   главный цикл.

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

typedef struct {
	u2_qslot_t        slot[U2_Q_SLOTS];
	volatile uint8_t  head;			// пишет только прерывание
	volatile uint8_t  tail;			// пишет только главный цикл
	volatile uint32_t drop;			// кадров не влезло в очередь
} u2_rxq_t;

static u2_rxq_t u2_rxq;

/* ---- передача: очередь заявок ------------------------------------------
   Вызывающие только кладут заявку, передаёт её главный цикл (uart2_tx_poll).
   Глубина с запасом: во время инициализации до главного цикла набирается
   ~18 команд подряд (перезагрузки, версии, конфигурация МКК двух плат). */
#define U2_TXQ_SLOTS	32
#define U2_WIN_MS		100U	/* окно ожидания ответа */
#define U2_WIN_MS_MET	250U	/* MKK_CMD_LIN_MET: ответ через 100 мс + запись */
#define U2_TX_TIMEOUT	20U		/* передача не завершилась - аварийный сброс */

typedef struct {
	uint8_t  mux;
	uint8_t  retries;	/* сколько раз повторить при отсутствии ответа */
	uint16_t len;
	uint16_t timeout_ms;
	uint16_t data[MAX_UART2_PACKET_SIZE];
} u2_txreq_t;

typedef struct {
	u2_txreq_t        req[U2_TXQ_SLOTS];
	uint8_t           head;
	uint8_t           tail;
	volatile uint32_t drop;
} u2_txq_t;

static u2_txq_t u2_txq;

/* ---- окно транзакции ----------------------------------------------------
   Одна транзакция в единицу времени: set_mux -> TX -> ждём ответ или таймаут. */
typedef enum {
	U2_TR_IDLE = 0,
	U2_TR_TX,
	U2_TR_WAIT,
	U2_TR_PAUSE
} u2_tr_state_t;

typedef struct {
	u2_tr_state_t     state;
	volatile BOOL     tx_done;		// выставляет прерывание по завершении передачи
	volatile BOOL     answered;		// модуль признал пакет ответом на заявку
	uint32_t          tx_tick;		// начало передачи (для аварийного сброса)
	uint32_t          tick;			// начало окна ожидания ответа
	volatile uint32_t to_cnt;		// таймаутов окна (ответа так и не было)
	volatile uint32_t retry;		// повторных отправок
	volatile uint32_t tx_err;		// передача не запустилась или не завершилась
} u2_win_t;

static u2_win_t u2_win;

static uint16_t uart2_rx_buf[MAX_UART2_PACKET_SIZE];
static uint16_t uart2_tx_buf[MAX_UART2_PACKET_SIZE];
//static uint8_t uart2_tx_buf_index = 0;

static uint32_t uart2_tick = 10;

/* ---- диагностика (печатается раз в 10 с) --------------------------------- */
typedef struct {
	volatile uint32_t rx_evt;		// вызовов HAL_UART2_RxEventCallback
	volatile uint32_t rcv;			// кадров дошло до uart2_rcv
	volatile uint32_t err;			// ошибок линии (ErrorCallback)
	volatile uint32_t flt;			// отброшено служебных кадров (отладка МКИ)
	volatile uint32_t start_ok;		// успешных взводов приёма
	volatile uint32_t start_busy;	// взвод вернул HAL_BUSY
	volatile uint32_t start_err;	// взвод вернул HAL_ERROR
	volatile uint32_t stuck;		// взвод не удался, а RxState не READY
	volatile uint32_t last_st;		// последний статус взвода
	volatile uint32_t wd;			// срабатываний сторожевого таймера
} u2_stat_t;

static u2_stat_t u2_stat;

static BOOL u2_start_failed = FALSE;			// последний взвод не удался
static uint32_t u2_start_fail_tick = 0;			// когда был последний неудачный взвод
static volatile uint32_t u2_rx_healthy_tick = 0;	// когда приём последний раз был исправен

#if U2_RX_DMA
extern DMA_HandleTypeDef hdma_usart2_rx;
#endif

static void u2_print_stat(void);


/* ---------------------------------------------------------------------------
   УРОВЕНЬ ЛОГИРОВАНИЯ UART2.

     0 - ничего не печатать (боевой режим, максимум скорости);
     1 - сокращенный: только строка статистики U2 cnt раз в 10 с и строки
         U2 to с пропущенной командой;
     2 - полный: плюс строка конфигурации U2 cfg и трасса принятых кадров R2
         (для отладки транспорта).

   Строка статистики U2 cnt (все поля - накопительные счетчики):
     rx    - сколько раз сработал прием: столько кадров физически принял DMA
     rcv   - сколько кадров дошло до разбора (uart2_rcv), без служебных
     err   - ошибки линии (ORE/FE/NE); по каждой срабатывает сторож приема
     push  - сколько кадров не влезло в очередь приема (u2_rxq) и потеряно
     ok    - успешных взводов приема: стартовый + по одному на кадр + сторож
     b     - взводов приема, вернувших HAL_BUSY
     se    - взводов приема, вернувших HAL_ERROR
     stuck - взвод не удался, а RxState остался не READY (залипание)
     st    - последний статус взвода: 0 = OK, 1 = ERROR, 2 = BUSY
     wd    - срабатываний сторожевого таймера приема (перезапусков)
     tdrop - заявок не влезло в очередь передачи (u2_txq) и потеряно
     to    - таймаутов окна: ответа не было даже после всех повторов
     txerr - передач, которые не запустились или не завершились
     flt   - отброшено служебных кадров (отладочный текст МКИ, команда 0x32)
     rtry  - повторных отправок заявки по таймауту

   Для сходимости: rx = rcv + flt, ok = rx + 1 (стартовый взвод) + wd.

   Строка U2 cfg (печатается только на уровне 2):
     dma   - приём через DMA (1) или через прерывания (0)
     tr    - трасса кадров включена
     arm   - приём взведён (RxState == BUSY_RX)
     dm    - бит DMAR в USART2->CR3 (приём разрешён на уровне UART)
     en    - бит EN потока DMA приёма
     ndtr  - сколько слов осталось принять в текущем взводе
     lisr  - флаги потока DMA приёма: FE/DME/TE/HT/TC
     ec    - huart2.ErrorCode (16 = HAL_UART_ERROR_DMA)

   Строка U2 to (уровень 1 и 2) - команда, на которую так и не пришел ответ:
     mux   - канал: 0 = МКИ, 1 = МКК1, 2 = МКК2, 3 = МУП
     cmd   - первый байт кадра запроса (код команды)
   --------------------------------------------------------------------------- */
/* 1 - без трассы R2 и строки U2 cfg: на время снятия метрик UART6 консоль
   на 9600 должна успевать печатать строки U6 cnt / U6 loop. */
#define U2_LOG_LEVEL		1

/* Трасса кадров есть только на полном уровне */
#define U2_TRACE			(U2_LOG_LEVEL >= 2)
#define U2_TRACE_TX			0

/* Hex-дамп 9-битных слов для необычных кадров (только вместе с трассой).
   Печатается не больше U2_TRACE_FULL_MAX раз - иначе консоль на 9600
   не успевает и теряет строки. */
#define U2_TRACE_FULL		1
#define U2_TRACE_FULL_MAX	30

#if U2_TRACE
static uint16_t u2_trace_seq = 0;

#if U2_TRACE_FULL
static uint16_t u2_trace_full_cnt = 0;
#endif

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
	/* Полный дамп только для необычных кадров и не больше U2_TRACE_FULL_MAX:
	   иначе консоль на 9600 не успевает и часть строк теряется. */
	if ((len != 3U) && (len != 4U) && (len != 5U) && (len != 29U) && (len != 31U) &&
			(u2_trace_full_cnt < U2_TRACE_FULL_MAX)) {
		static char hex[MAX_UART2_PACKET_SIZE * 4 + 1];

		u2_trace_full_cnt++;
		u2_trace_hex(hex, pkt, len);

		ulog_fmt("%c2 %u %u %u %04X %s" CRLF, dir,
				(unsigned int)u2_trace_seq, (unsigned int)mux,
				(unsigned int)len, (unsigned int)crc, hex);
		return;
	}
#endif

	ulog_fmt("%c2 %u %u %u %04X" CRLF, dir,
			(unsigned int)u2_trace_seq, (unsigned int)mux,
			(unsigned int)len, (unsigned int)crc);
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

	u2_stat.rx_evt++;

	if (Size == 0) {
		uart2_rx_start();
		return;
	}

	if (Size >= MAX_UART2_PACKET_SIZE) Size = MAX_UART2_PACKET_SIZE - 1;

	next = (uint8_t)((u2_rxq.head + 1U) % U2_Q_SLOTS);

	if (next != u2_rxq.tail) {
		u2_rxq.slot[u2_rxq.head].mux = (uint16_t)uart2_get_mux();
		u2_rxq.slot[u2_rxq.head].len = Size;
		memcpy(u2_rxq.slot[u2_rxq.head].data, uart2_rx_buf, Size * 2);
		u2_rxq.head = next;
	}
	else {
		u2_rxq.drop++;		/* очередь полна - кадр отброшен */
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

	u2_stat.last_st = (uint32_t)st;

	if (st == HAL_OK) {
		u2_stat.start_ok++;
		u2_start_failed = FALSE;
	}
	else {
		if (st == HAL_BUSY) u2_stat.start_busy++;
		else u2_stat.start_err++;

		u2_start_failed = TRUE;
		u2_start_fail_tick = HAL_GetTick();
	}

	if ((st != HAL_OK) && (huart2.RxState != HAL_UART_STATE_READY)) u2_stat.stuck++;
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

	u2_stat.wd++;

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
	uint8_t next;


	if (!packet || !packet_len) return;

#if U2_TRACE && U2_TRACE_TX
	u2_trace('T', (uint8_t)mux, packet, packet_len);
#endif

	if (packet_len > MAX_UART2_PACKET_SIZE) packet_len = MAX_UART2_PACKET_SIZE;

	next = (uint8_t)((u2_txq.head + 1U) % U2_TXQ_SLOTS);
	if (next == u2_txq.tail) {			/* очередь заявок полна */
		u2_txq.drop++;
		return;
	}

	u2_txq.req[u2_txq.head].mux = (uint8_t)mux;
	u2_txq.req[u2_txq.head].retries = 1;		/* один повтор, если ответа нет */
	u2_txq.req[u2_txq.head].len = packet_len;
	u2_txq.req[u2_txq.head].timeout_ms =
			(packet[0] == (uint16_t)(0x100U | MKK_CMD_LIN_MET)) ? U2_WIN_MS_MET : U2_WIN_MS;

	memcpy(u2_txq.req[u2_txq.head].data, packet, packet_len * 2);

	u2_txq.head = next;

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


void uart2_tx_cplt(void)
{
	u2_win.tx_done = TRUE;
}


/* Поставить в очередь паузу: заявка не передается, окно просто ждет ms.
   Нужна, когда после команды (например REBOOT) устройство должно прийти в
   себя и нельзя слать следующую команду сразу. */
void uart2_pause(uint16_t ms)
{
	uint8_t next;

	if (ms == 0) return;

	next = (uint8_t)((u2_txq.head + 1U) % U2_TXQ_SLOTS);
	if (next == u2_txq.tail) {			/* очередь заявок полна */
		u2_txq.drop++;
		return;
	}

	u2_txq.req[u2_txq.head].mux = 0;
	u2_txq.req[u2_txq.head].retries = 0;
	u2_txq.req[u2_txq.head].len = 0;	/* 0 - пауза, а не передача */
	u2_txq.req[u2_txq.head].timeout_ms = ms;

	u2_txq.head = next;
}


static void u2_tx_close(void)
{
	u2_txq.tail = (uint8_t)((u2_txq.tail + 1U) % U2_TXQ_SLOTS);
	u2_win.state = U2_TR_IDLE;
}


/* Окно транзакции. Вызывается из главного цикла каждый проход.
   IDLE -> (есть заявка) -> set_mux, выбросить принятое, TX
   TX   -> ждём флаг завершения передачи
   WAIT -> ждём ответ (кадр разобран) или таймаут, затем следующая заявка. */
void uart2_tx_poll(void)
{
	u2_txreq_t * r;
	HAL_StatusTypeDef st;

	switch (u2_win.state) {
	case U2_TR_IDLE:
		if (u2_txq.tail == u2_txq.head) return;

		r = &u2_txq.req[u2_txq.tail];

		if (r->len == 0) {			/* пауза: линию не трогаем */
			u2_win.tick = HAL_GetTick();
			u2_win.state = U2_TR_PAUSE;
			return;
		}

		if (huart2.gState != HAL_UART_STATE_READY) return;

		/* Новый канал: всё, что успело прийти до сих пор, к нему не относится.
		   Признак ответа сбрасываем здесь же - его выставит модуль, когда
		   разберет настоящий ответ на эту заявку. */
		u2_rxq.tail = u2_rxq.head;
		u2_win.answered = FALSE;

		uart2_set_mux((uart2_mux_t)r->mux);

		memcpy(uart2_tx_buf, r->data, r->len * 2);
		u2_win.tx_done = FALSE;

#if U2_TX_DMA
		st = HAL_UART_Transmit_DMA(&huart2, (uint8_t *)uart2_tx_buf, r->len);
#else
		st = HAL_UART_Transmit_IT(&huart2, (uint8_t *)uart2_tx_buf, r->len);
#endif

		if (st != HAL_OK) {
			u2_win.tx_err++;
			u2_tx_close();
			return;
		}

		u2_win.tx_tick = HAL_GetTick();
		u2_win.state = U2_TR_TX;
		break;

	case U2_TR_TX:
		if (u2_win.tx_done) {
			u2_win.tx_done = FALSE;
			u2_win.tick = HAL_GetTick();	/* таймаут считаем от конца передачи */
			u2_win.state = U2_TR_WAIT;
		}
		else if (HAL_DiffTick(u2_win.tx_tick) >= U2_TX_TIMEOUT) {
			(void)HAL_UART_AbortTransmit(&huart2);
			u2_win.tx_err++;
			u2_tx_close();
		}
		break;

	case U2_TR_WAIT:
		if (u2_win.answered) {
			u2_tx_close();			/* модуль признал пакет ответом */
		}
		else if (HAL_DiffTick(u2_win.tick) >= u2_txq.req[u2_txq.tail].timeout_ms) {
			if (u2_txq.req[u2_txq.tail].retries > 0) {
				/* ответа нет - повторяем ту же заявку еще раз */
				u2_txq.req[u2_txq.tail].retries--;
				u2_win.retry++;
				u2_win.state = U2_TR_IDLE;
			}
			else {
				u2_win.to_cnt++;
#if U2_LOG_LEVEL >= 1
				ulog_fmt(CONM"U2 to mux=%u cmd=%02X"CRLF,
						(unsigned int)u2_txq.req[u2_txq.tail].mux,
						(unsigned int)(u2_txq.req[u2_txq.tail].data[0] & 0xFF));
#endif
				u2_tx_close();
			}
		}
		break;

	case U2_TR_PAUSE:
		if (HAL_DiffTick(u2_win.tick) >= u2_txq.req[u2_txq.tail].timeout_ms) {
			u2_tx_close();
		}
		break;

	default:
		u2_win.state = U2_TR_IDLE;
		break;
	}
}




void uart2_rcv(uint16_t mux, uint16_t * packet, uint16_t packet_len)
{
	BOOL done = FALSE;

	/* Служебные (отладочные) кадры МКИ в протокол не пускаем: они не ответ
	   на команду, но занимают место в логе и в разборе. */
	if ((mux == UART2_MUX_MKI) && mki_is_service(packet, packet_len)) {
		u2_stat.flt++;
		return;
	}

	u2_stat.rcv++;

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

	/* Модуль сам решает, является ли пакет полноценным ответом на нашу
	   команду: транспорт протоколов не знает. */
	switch (mux) {
		case UART2_MUX_MKI:
			done = mki_rcv(packet, packet_len);
		break;
		case UART2_MUX_MKKL_1:
			done = mkk_rcv(UART2_MUX_MKKL_1, packet, packet_len);
		break;
		case UART2_MUX_MKKL_2:
			done = mkk_rcv(UART2_MUX_MKKL_2, packet, packet_len);
		break;
		case UART2_MUX_MUP:
			done = mup_rcv(packet, packet_len);
		break;
		default: break;
	}

	if (done) u2_win.answered = TRUE;
}

void uart2_task_data(void)
{
	while (u2_rxq.tail != u2_rxq.head) {
		uart2_rcv(u2_rxq.slot[u2_rxq.tail].mux, u2_rxq.slot[u2_rxq.tail].data, u2_rxq.slot[u2_rxq.tail].len);
		u2_rxq.tail = (uint8_t)((u2_rxq.tail + 1U) % U2_Q_SLOTS);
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


/* Диагностика транспорта: печатается раз в 10 с вместе с опросом МУП.
   Состав вывода зависит от U2_LOG_LEVEL (описание полей - выше, у уровня). */
static void u2_print_stat(void)
{
#if U2_LOG_LEVEL >= 2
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
#endif /* U2_LOG_LEVEL >= 2 */

#if U2_LOG_LEVEL >= 1
	ulog_fmt(CONM"U2 cnt rx=%lu rcv=%lu err=%lu push=%lu ok=%lu b=%lu se=%lu stuck=%lu st=%lu wd=%lu tdrop=%lu to=%lu txerr=%lu flt=%lu rtry=%lu"CRLF,
			(unsigned long)u2_stat.rx_evt, (unsigned long)u2_stat.rcv,
			(unsigned long)u2_stat.err, (unsigned long)u2_rxq.drop,
			(unsigned long)u2_stat.start_ok, (unsigned long)u2_stat.start_busy,
			(unsigned long)u2_stat.start_err, (unsigned long)u2_stat.stuck,
			(unsigned long)u2_stat.last_st, (unsigned long)u2_stat.wd,
			(unsigned long)u2_txq.drop, (unsigned long)u2_win.to_cnt,
			(unsigned long)u2_win.tx_err, (unsigned long)u2_stat.flt,
			(unsigned long)u2_win.retry);
#endif /* U2_LOG_LEVEL >= 1 */
}

void uart2_error_cb(void)
{
	u2_stat.err++;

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

	/* Опрос клавиши МКИ больше не привязан к этому тику: им занимается
	   mki_task() по фронту линии INT (см. mki.c). */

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

