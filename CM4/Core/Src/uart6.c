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


/* ---- приём: очередь принятых кадров ------------------------------------
   Статическое кольцо слотов: в прерывании нет ни malloc, ни обхода списка -
   только копирование в слот. Голову пишет только прерывание, хвост - только
   главный цикл. Раньше здесь был dynamic_buf, а dynamic_buf_push() вызывал
   malloc прямо из прерывания USART6: фрагментация и непредсказуемое время
   в ISR. */
#define U6_RXQ_SLOTS	8

typedef struct {
	uint8_t  mux;
	uint16_t len;
	uint8_t  data[MAX_UART6_PACKET_RX_SIZE];
} u6_rxslot_t;

typedef struct {
	u6_rxslot_t       slot[U6_RXQ_SLOTS];
	volatile uint8_t  head;				/* пишет только прерывание */
	volatile uint8_t  tail;				/* пишет только главный цикл */
} u6_rxq_t;

static u6_rxq_t u6_rxq;

/* ---- состояние по ролям -------------------------------------------------
   Каждая структура описывает одну роль, даже если она одна: видно, какие
   поля меняются вместе (взвод приёма и его сторож, тик периодики, проба
   главного цикла), и не приходится держать десяток разноимённых статиков. */

/* Тик периодики: 50 мс на единицу, полный цикл 0..80 (4,05 с). */
static struct {
	uint8_t tick;
} u6_task;

/* Состояние приёма: взвод, сторож и метка последнего принятого байта. */
static struct {
#if !U6_RX_DMA
	uint8_t  buf[MAX_UART6_PACKET_RX_SIZE];	/* буфер HAL в режиме прерываний */
#endif
	BOOL     arm_failed;			/* взвод приёма не удался */
	uint32_t arm_fail_tick;			/* когда не удался (тормоз повторов) */
	BOOL     bad;					/* приём сломался, ждём U6_RX_WD_MS */
	uint32_t bad_tick;
	volatile uint32_t last_tick;	/* когда последний раз принимали байты */
	BOOL     wl_counted;			/* отложение по занятой линии посчитано */
} u6_rx;


/* ---------------------------------------------------------------------------
   ДИАГНОСТИКА UART6 (ПД/УМ).

   Задача разделов 2-4 плана: снять метрики ДО переделки транспорта на
   неблокирующую передачу и тем же набором счётчиков проверить результат
   ПОСЛЕ, чтобы сравнение было честным.

   U6_LOG_LEVEL - единственный переключатель объёма диагностики:
     0 - молчать (боевой режим): ничего не печатается, счётчики работают;
     1 - строка U6 cnt и строка U6 loop раз в ~4 с;
     2 - плюс замеры: U6 ans (ответ ПД на INFO_RES) и U6 led (задержка
         индикации), печатаются только при изменении;
     3 - плюс дампы битых кадров R6bad (до U6_BAD_DUMP_MAX штук);
     4 - плюс трасса кадров T6/R6 (hex-дамп, до U6_TRACE_MAX штук).

   Уровни только подавляют печать: счётчики (в том числе xtx) считаются
   всегда, чтобы метрики не зависели от выбранного уровня.

   Строка U6 cnt (все поля накопительные):
     tx    - вызовов uart6_transmit (заявок на передачу)
     drop  - заявок не влезло в очередь передачи (u6_txq) и потеряно
     err   - передач, которые HAL_UART_Transmit_IT/DMA не запустил
     tmo   - передач, прерванных по таймауту
     done  - завершений передачи (HAL_UART6_TxCpltCallback)
     rx    - срабатываний приёма (HAL_UART6_RxEventCallback)
     ok    - кадров положено в приёмный буфер
     sh    - событий приёма короче 7 байт (отброшено)
     bad   - отброшено по несовпадению длины (is_correct_datalen)
     crc   - отброшено по CRC16 (uart6_rcv)
     ovf   - кадров не влезло в приёмную очередь (u6_rxq) и потеряно
     lin   - ошибок линии USART6 (ORE/FE/NE)
     arm   - успешных взводов приёма (старт + перевзводы из колбэка)
     wd    - срабатываний сторожа приёма (приём был не взведён дольше U6_RX_WD_MS)
     echo  - кадров, принятых во время нашей передачи (эхо линии, отброшено)
     qmax  - максимальная глубина очереди передачи за прогон
     gap   - кадров, которые ждали в очереди больше U6_GAP_WAIT_MS
     qw    - суммарное ожидание кадров в очереди, мс
     wl    - кадров отложено защитой "линия занята" (приём ещё не стих)
     xtx   - битых кадров, чей приём шёл одновременно с нашей передачей
             (прямое указание на наложение на линии)
     blk   - суммарное время внутри uart6_transmit, мкс: на этапе 1 это только
             копирование заявки, а не передача
     blkmax- худший вызов uart6_transmit, мкс
     dly   - суммарное время в HAL_Delay, мкс (на этапе 1 должно остаться 0)

   Строка U6 loop:
     it    - итераций главного цикла за окно печати
     hz    - частота итераций
     maxus - худшая итерация за всё время, мкс
     o5/o10/o50 - итераций дольше 5/10/50 мс за всё время

   Почему это метрики: uart6_transmit вызывается из timers_on_50ms, то есть
   из главного цикла, и блокирует его на HAL_Delay + время передачи. Всё, что
   ждёт цикла (окно UART2, консоль, сеть, МКИ), стоит ровно столько же.
   --------------------------------------------------------------------------- */
#ifndef U6_LOG_LEVEL
#define U6_LOG_LEVEL		1
#endif
#define U6_TRACE			(U6_LOG_LEVEL >= 4)
#define U6_CYC_PER_US		(BASE_CM4_FREQUENCY / 1000000U)

typedef struct {
	volatile uint32_t tx;
	volatile uint32_t drop;
	volatile uint32_t err;
	volatile uint32_t tmo;
	volatile uint32_t done;
	volatile uint32_t rx;
	volatile uint32_t ok;
	volatile uint32_t sh;
	volatile uint32_t bad;
	volatile uint32_t crc;
	volatile uint32_t ovf;
	volatile uint32_t lin;
	volatile uint32_t arm;
	volatile uint32_t wd;
	volatile uint32_t echo;
	volatile uint32_t qmax;
	volatile uint32_t gap;
	volatile uint32_t qw;
	volatile uint32_t wline;		/* кадров отложено защитой "линия занята" */
	volatile uint32_t xtx;			/* битых кадров пришло во время нашей передачи */
	volatile uint32_t blk;
	volatile uint32_t blkmax;
	volatile uint32_t dly;
} u6_stat_t;

static u6_stat_t u6_stat;

/* ---- диагностика кадров и задержки индикации ----------------------------
   Консоль 9600 не успевает за потоком кадров, поэтому трассу ограничиваем
   U6_TRACE_MAX кадрами: этого хватает, чтобы увидеть, чем панель отвечает на
   опрос и с какой задержкой.

   Задержка индикации: метка ставится на кадре от ПД, а измеряется в момент,
   когда из CM7 в CM4 пришла команда MKI_PAINT_LED_FROM_LINES - то есть путь
   «панель -> CM4 -> CM7 -> CM4» без самой панели и МКИ. */
#define U6_TRACE_MAX	40U		/* сколько кадров печатать в трассе */

static struct {
	uint32_t printed;			/* кадров уже напечатано */
	uint32_t last_query_tick;	/* когда ушёл последний опрос ПД */
	uint32_t pd_tick;			/* когда пришёл последний кадр от ПД */
	uint32_t led_n;				/* сколько раз пришла команда на МКИ */
	uint32_t led_sum;			/* суммарная задержка, мс */
	uint32_t led_max;			/* худшая задержка, мс */
	uint32_t led_printed;		/* сколько уже напечатали */
	uint32_t bad_printed;		/* сколько битых кадров уже напечатали */
	uint32_t last_rx_tick;		/* когда пришёл предыдущий целый кадр */

	/* Замер ответа ПД на наш INFO_RES: метка на момент отправки и статистика
	   времени до следующего кадра от того же адреса. */
	BOOL     pend;				/* ждём кадр от pend_addr */
	uint8_t  pend_addr;
	uint32_t pend_cyc;			/* CYCCNT в момент отправки */
	uint32_t ans_n;
	uint32_t ans_sum_us;
	uint32_t ans_max_us;
	uint32_t ans_printed;
} u6_diag;

/* Диагностика: счётчик тактов ядра для замеров в микросекундах. */
static struct {
	BOOL ready;						/* DWT уже включён */
} u6_dwt;

/* DWT->CYCCNT: счётчик тактов ядра (240 МГц -> 4.17 нс). Тот же приём, что
   в console.c для LOGTEST, отдельной периферии не требует. */
static void u6_dwt_init(void)
{
	if (u6_dwt.ready) return;

	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	u6_dwt.ready = TRUE;
}

static uint32_t u6_us_since(uint32_t c0)
{
	return (DWT->CYCCNT - c0) / U6_CYC_PER_US;
}

/* Проба главного цикла: сколько итераций, худшая итерация, сколько было
   дольше 5/10/50 мс. */
static struct {
	uint32_t prev;					/* CYCCNT предыдущей итерации */
	volatile uint32_t it;			/* счётчик итераций */
	volatile uint32_t max_us;		/* худшая итерация, мкс */
	volatile uint32_t o5, o10, o50;
	uint32_t last_it;
	uint32_t last_tick;
} u6_loop;

void uart6_loop_probe(void)
{
	uint32_t now, dt;

	u6_dwt_init();

	now = DWT->CYCCNT;
	if (u6_loop.prev == 0) {
		u6_loop.prev = now;
		u6_loop.last_tick = HAL_GetTick();
		return;
	}

	dt = (now - u6_loop.prev) / U6_CYC_PER_US;
	u6_loop.prev = now;

	u6_loop.it++;
	if (dt > u6_loop.max_us) u6_loop.max_us = dt;
	if (dt > 5000U) u6_loop.o5++;
	if (dt > 10000U) u6_loop.o10++;
	if (dt > 50000U) u6_loop.o50++;
}

static void u6_print_stat(void)
{
#if U6_LOG_LEVEL >= 1
	uint32_t now, it, diff_ms, hz;

	now = HAL_GetTick();
	it = u6_loop.it - u6_loop.last_it;
	u6_loop.last_it = u6_loop.it;
	diff_ms = now - u6_loop.last_tick;
	u6_loop.last_tick = now;
	hz = diff_ms ? (it * 1000U) / diff_ms : 0;

	ulog_fmt(CONM"U6 cnt tx=%lu drop=%lu err=%lu tmo=%lu done=%lu rx=%lu ok=%lu sh=%lu bad=%lu crc=%lu xtx=%lu ovf=%lu lin=%lu arm=%lu wd=%lu echo=%lu qmax=%lu gap=%lu qw=%lu wl=%lu blk=%lu blkmax=%lu dly=%lu"CRLF,
			(unsigned long)u6_stat.tx, (unsigned long)u6_stat.drop,
			(unsigned long)u6_stat.err, (unsigned long)u6_stat.tmo,
			(unsigned long)u6_stat.done, (unsigned long)u6_stat.rx,
			(unsigned long)u6_stat.ok, (unsigned long)u6_stat.sh,
			(unsigned long)u6_stat.bad, (unsigned long)u6_stat.crc,
			(unsigned long)u6_stat.xtx, (unsigned long)u6_stat.ovf,
			(unsigned long)u6_stat.lin,
			(unsigned long)u6_stat.arm, (unsigned long)u6_stat.wd,
			(unsigned long)u6_stat.echo, (unsigned long)u6_stat.qmax,
			(unsigned long)u6_stat.gap, (unsigned long)u6_stat.qw,
			(unsigned long)u6_stat.wline,
			(unsigned long)u6_stat.blk, (unsigned long)u6_stat.blkmax,
			(unsigned long)u6_stat.dly);

	ulog_fmt(CONM"U6 loop it=%lu hz=%lu maxus=%lu o5=%lu o10=%lu o50=%lu"CRLF,
			(unsigned long)it, (unsigned long)hz,
			(unsigned long)u6_loop.max_us, (unsigned long)u6_loop.o5,
			(unsigned long)u6_loop.o10, (unsigned long)u6_loop.o50);

#if U6_LOG_LEVEL >= 2
	if (u6_diag.led_n != u6_diag.led_printed) {
		u6_diag.led_printed = u6_diag.led_n;
		ulog_fmt(CONM"U6 led n=%lu avg=%lu max=%lu ms"CRLF,
				(unsigned long)u6_diag.led_n,
				(unsigned long)(u6_diag.led_sum / u6_diag.led_n),
				(unsigned long)u6_diag.led_max);
	}

	if (u6_diag.ans_n != u6_diag.ans_printed) {
		u6_diag.ans_printed = u6_diag.ans_n;
		ulog_fmt(CONM"U6 ans n=%lu avg=%lu max=%lu us"CRLF,
				(unsigned long)u6_diag.ans_n,
				(unsigned long)(u6_diag.ans_sum_us / u6_diag.ans_n),
				(unsigned long)u6_diag.ans_max_us);
	}
#endif /* U6_LOG_LEVEL >= 2 */
#endif /* U6_LOG_LEVEL >= 1 */
}


/* ---- передача: очередь заявок ------------------------------------------
   Вызывающие (опрос ПД/УМ, кадры из CM7 через CORE_CMD_PD_SEND) только кладут
   заявку в статическое кольцо. Передаёт её главный цикл: uart6_tx_poll().
   Глубина с запасом на пачку ответов панелей: на линии ПД может быть до
   шести пультов, каждый ответ порождает ответ из CM7, а между кадрами
   держится пауза U6_TX_GAP_MS. 16 слотов = 6,5 КБ статики (без malloc). */
#define U6_TXQ_SLOTS	16

typedef struct {
	uint8_t  mux;
	uint16_t len;
	uint32_t tick;						// когда заявка поставлена в очередь
	uint8_t  data[MAX_UART6_PACKET_TX_SIZE];
} u6_txreq_t;

typedef struct {
	u6_txreq_t        req[U6_TXQ_SLOTS];
	volatile uint8_t  head;				// пишет главный цикл
	volatile uint8_t  tail;				// пишет главный цикл
} u6_txq_t;

static u6_txq_t u6_txq;

/* ---- состояние передатчика ----------------------------------------------
   Одна передача в единицу времени. DE (UART_SAD_EN) поднимается перед стартом
   и снимается в прерывании по завершении - это момент после последнего
   стоп-бита, ровно как было при блокирующей передаче. */
#define U6_TX_GAP_MS		5U		/* пауза между кадрами (было 50 мс) */
#define U6_LINE_IDLE_MS		3U		/* столько ждём тишины после последнего принятого байта */
#define U6_GAP_WAIT_MS		5U		/* с какого ожидания в очереди считать gap */
#define U6_TX_TMO_MS(len)	(10U + ((uint32_t)(len) / 10U))	/* 87 мкс/байт + запас */

typedef enum {
	U6_TX_IDLE = 0,
	U6_TX_BUSY
} u6_tx_state_t;

static struct {
	volatile u6_tx_state_t state;
	volatile uint32_t      start_tick;		/* начало передачи (для таймаута) */
	volatile uint32_t      start_cyc;		/* CYCCNT начала передачи (для dts) */
	volatile uint32_t      timeout_ms;
	volatile uint32_t      last_end_tick;	/* конец последней передачи (пауза) */
	volatile uint8_t       mux;				/* канал текущей передачи */
	volatile BOOL          started;			/* была ли уже хоть одна передача */
} u6_tx;

/* Напечатать кадр, не прошедший CRC. По времени видно природу порчи:
     dt   - сколько мс прошло с предыдущего целого кадра; малое dt (3...6 мс)
            значит «панель ответила сразу после своего кадра», то есть кадр
            наложился на нашу передачу;
     TX   - приём шёл одновременно с нашей передачей.

   Печатаем не больше U6_BAD_DUMP_MAX кадров за прогон, чтобы не забить
   консоль 9600. */
#define U6_BAD_DUMP_MAX		10U
#define U6_OVERLAP_MS		5U	/* сколько мс после конца передачи считаем пересечением */

static void u6_rx_bad_dump(const uint8_t * data, uint16_t frame_len, uint16_t avail, uint8_t mux)
{
	BOOL overlap;

	overlap = (u6_tx.state == U6_TX_BUSY) ||
			(u6_tx.started && (HAL_DiffTick(u6_tx.last_end_tick) <= U6_OVERLAP_MS));
	if (overlap) u6_stat.xtx++;

#if U6_LOG_LEVEL >= 3
	{
		uint32_t dt, dts;
		char dts_str[12];

		dt = HAL_DiffTick(u6_diag.last_rx_tick);

		if (overlap) {
			dts = u6_us_since(u6_tx.start_cyc);
			snprintf(dts_str, sizeof(dts_str), "%lu", (unsigned long)dts);
		}
		else {
			dts_str[0] = '-';
			dts_str[1] = '-';
			dts_str[2] = 0;
		}

		if (u6_diag.bad_printed >= U6_BAD_DUMP_MAX) return;

		u6_diag.bad_printed++;

		ulog_fmt(CONM"R6bad(%d %d/%d dt=%lu dts=%s) ", (int)mux, (int)frame_len,
				(int)avail, (unsigned long)dt, dts_str);
		ulogmem((uint8_t *)data, frame_len, FALSE);

		/* Байты за объявленной длиной: если кадр панели на самом деле длиннее,
		   его CRC лежит дальше, а не в последних двух байтах. */
		if (avail > frame_len) {
			ulog(" | ");
			ulogmem((uint8_t *)&data[frame_len], (uint16_t)(avail - frame_len), FALSE);
		}
		ulog(CRLF);
	}
#else
	(void)data;
	(void)frame_len;
	(void)avail;
	(void)mux;
#endif /* U6_LOG_LEVEL >= 3 */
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

/* ---- приём --------------------------------------------------------------
   Приём взведён постоянно: один раз на старте (uart6_rx_start), и больше не
   перевзводится - ни на каждый кадр, ни вокруг передачи. Раньше на каждый
   кадр приходилась пара AbortReceive_IT / ReceiveToIdle_IT, и в этом окне
   ответ мог потеряться.

   U6_RX_DMA = 1: DMA2_Stream3 в циклическом режиме непрерывно пишет в кольцо
   u6_ring.ring. Кадры достаём по длине из заголовка ПИВ, IDLE служит признаком
   конца пачки и ресинхронизации после обрывка.
   U6_RX_DMA = 0: приём по прерываниям, кадр собирает HAL по IDLE. */
#define U6_RX_WD_MS			200U	/* сколько терпим невзведённый приём */
#define U6_RX_ARM_RETRY_MS	100U	/* тормоз повторов после неудачного взвода */

#if U6_RX_DMA
extern DMA_HandleTypeDef hdma_usart6_rx;

#define U6_RIN_SIZE			512U	/* кольцо приёма, байт (~44 мс линии) */
#define U6_ASM_SIZE			MAX_UART6_PACKET_RX_SIZE	/* сборщик кадра */

/* Кольцевой приём: память кольца, позиция разбора и линейный сборщик кадра,
   из которого парсер достаёт готовые кадры. */
static struct {
	uint8_t  ring[U6_RIN_SIZE];		/* кольцо, пишет DMA */
	uint16_t old_pos;				/* сколько уже забрали из кольца */
	uint8_t  asm_buf[U6_ASM_SIZE];	/* линейный сборщик кадра */
	uint16_t asm_len;
	uint8_t  asm_mux;				/* канал, на котором принята пачка */
} u6_ring;

/* Отдать готовый кадр в очередь разбора. */
static void u6_rx_push_frame(const uint8_t * data, uint16_t len, uint8_t mux)
{
	uint8_t next = (uint8_t)((u6_rxq.head + 1U) % U6_RXQ_SLOTS);

	if (next == u6_rxq.tail) {
		u6_stat.ovf++;
		return;
	}

	u6_rxq.slot[u6_rxq.head].mux = mux;
	u6_rxq.slot[u6_rxq.head].len = len;
	memcpy(u6_rxq.slot[u6_rxq.head].data, data, len);
	u6_rxq.head = next;
	u6_stat.ok++;
}

/* Разобрать сборщик: пока в нём есть целый кадр - отдаём его в очередь. */
static void u6_rx_parse(void)
{
	uint16_t total;

	while (u6_ring.asm_len >= 7U) {
		total = (uint16_t)(6U + ((uint16_t)u6_ring.asm_buf[2] << 8) + u6_ring.asm_buf[3]);

		if ((total < 7U) || (total > U6_ASM_SIZE)) {
			/* длина в заголовке бессмысленная - ищем следующий кадр */
			u6_stat.bad++;
			u6_ring.asm_len--;
			memmove(u6_ring.asm_buf, &u6_ring.asm_buf[1], u6_ring.asm_len);
			continue;
		}

		if (u6_ring.asm_len < total) return;			/* ждём остаток */

		if (!is_correct_crc16(u6_ring.asm_buf, total)) {
			u6_stat.crc++;
			u6_rx_bad_dump(u6_ring.asm_buf, total, u6_ring.asm_len, u6_ring.asm_mux);
			u6_ring.asm_len--;
			memmove(u6_ring.asm_buf, &u6_ring.asm_buf[1], u6_ring.asm_len);
			continue;
		}

		u6_rx_push_frame(u6_ring.asm_buf, total, u6_ring.asm_mux);

		u6_ring.asm_len = (uint16_t)(u6_ring.asm_len - total);
		if (u6_ring.asm_len) memmove(u6_ring.asm_buf, &u6_ring.asm_buf[total], u6_ring.asm_len);
	}
}

/* Забрать из кольца новые байты и разобрать то, что сложилось в кадры.
   idle = TRUE - линия замолчала: недобранный хвост выбрасываем. */
static void u6_ring_process(BOOL idle)
{
	uint16_t pos, delta, start, first;

	pos = (uint16_t)(U6_RIN_SIZE - __HAL_DMA_GET_COUNTER(&hdma_usart6_rx));
	if (pos >= U6_RIN_SIZE) pos = 0;	/* NDTR = 0 на моменте переполнения */

	delta = (uint16_t)((pos + U6_RIN_SIZE - u6_ring.old_pos) % U6_RIN_SIZE);
	start = u6_ring.old_pos;
	u6_ring.old_pos = pos;

	if (delta) {
		u6_rx.last_tick = HAL_GetTick();
		u6_ring.asm_mux = (uint8_t)uart6_get_mux();

		if (((uint32_t)u6_ring.asm_len + delta) > U6_ASM_SIZE) {
			/* не успеваем разбирать - теряем накопленное */
			u6_stat.ovf++;
			u6_ring.asm_len = 0;
		}

		first = (uint16_t)(U6_RIN_SIZE - start);
		if (first > delta) first = delta;

		memcpy(&u6_ring.asm_buf[u6_ring.asm_len], &u6_ring.ring[start], first);
		if (delta > first) {
			memcpy(&u6_ring.asm_buf[u6_ring.asm_len + first], &u6_ring.ring[0],
					(size_t)(delta - first));
		}
		u6_ring.asm_len = (uint16_t)(u6_ring.asm_len + delta);

		u6_rx_parse();
	}

	if (idle && u6_ring.asm_len) {
		/* пачка закончилась, а целого кадра нет - это обрывок */
		u6_stat.bad++;
		u6_ring.asm_len = 0;
	}
}
#endif /* U6_RX_DMA */

/* Взвести приём. В DMA-режиме - один раз на старте (дальше поток идёт сам),
   в режиме прерываний - заново на каждый кадр. */
void uart6_rx_start(void)
{
	HAL_StatusTypeDef st;

	if (huart6.RxState != HAL_UART_STATE_READY) return;

	/* После неудачного взвода не дёргаем HAL каждый проход главного цикла. */
	if (u6_rx.arm_failed && (HAL_DiffTick(u6_rx.arm_fail_tick) < U6_RX_ARM_RETRY_MS)) return;

#if U6_RX_DMA
	st = HAL_UARTEx_ReceiveToIdle_DMA(&huart6, u6_ring.ring, U6_RIN_SIZE);
	u6_ring.old_pos = 0;
	u6_ring.asm_len = 0;
#else
	st = HAL_UARTEx_ReceiveToIdle_IT(&huart6, u6_rx.buf, sizeof(u6_rx.buf));
#endif

	if (st == HAL_OK) {
		u6_stat.arm++;
		u6_rx.arm_failed = FALSE;
	}
	else {
		u6_rx.arm_failed = TRUE;
		u6_rx.arm_fail_tick = HAL_GetTick();
	}
}

/* Приём в рабочем состоянии? Проверяем не только софтовое состояние HAL,
   но и железо: иначе залипший RxState=BUSY_RX выглядит как норма. */
static BOOL u6_rx_is_healthy(void)
{
	if (huart6.RxState != HAL_UART_STATE_BUSY_RX) return FALSE;

#if U6_RX_DMA
	if (READ_BIT(USART6->CR3, USART_CR3_DMAR) == 0U) return FALSE;
	if ((DMA2_Stream3->CR & DMA_SxCR_EN) == 0U) return FALSE;
#else
	if (READ_BIT(USART6->CR1, USART_CR1_RXNEIE_RXFNEIE) == 0U) return FALSE;
#endif

	return TRUE;
}

/* Сторож приёма USART6. Вызывается раз в 50 мс из timers_on_50ms(), а не из
   главного цикла: на каждой итерации это стоило заметной доли времени
   (частота цикла падала с ~281 до ~178 тыс/с). Перевзвод в U6_RX_WD_MS
   (200 мс) при таком периоде всё равно срабатывает вовремя.
   Норма: приём взведён - просто сбрасываем признак. Если приём неисправен
   дольше U6_RX_WD_MS - сбрасываем залипшее состояние HAL и взводим заново:
   колбэков в таком состоянии уже не будет. */
void uart6_rx_watchdog(void)
{
	if (u6_rx_is_healthy()) {
		u6_rx.bad = FALSE;
		return;
	}

	if (!u6_rx.bad) {					/* приём только что сломался */
		u6_rx.bad = TRUE;
		u6_rx.bad_tick = HAL_GetTick();
		return;
	}

	if (HAL_DiffTick(u6_rx.bad_tick) < U6_RX_WD_MS) return;

	u6_stat.wd++;

	(void)HAL_UART_AbortReceive(&huart6);

#if U6_RX_DMA
	(void)HAL_DMA_Abort(&hdma_usart6_rx);
#endif

	huart6.RxState = HAL_UART_STATE_READY;
	huart6.ReceptionType = HAL_UART_RECEPTION_STANDARD;
	huart6.ErrorCode = HAL_UART_ERROR_NONE;

	u6_rx.arm_failed = FALSE;
	u6_rx.bad = FALSE;
	uart6_rx_start();
}

/* Передача завершена (прерывание по TC): снимаем DE и отмечаем конец кадра.
   Приём не трогаем - он и так взведён. */
void HAL_UART6_TxCpltCallback(void)
{
	u6_stat.done++;

	PIN_CLR(UART_SAD_EN); //DE(tx) - active high, RE(rx) - active low

	u6_tx.last_end_tick = HAL_GetTick();
	u6_tx.started = TRUE;
	u6_tx.state = U6_TX_IDLE;
}

void HAL_UART6_RxEventCallback(uint16_t Size)
{
#if U6_RX_DMA
	BOOL idle;

	(void)Size;							/* в кольцевом режиме позицию берём из NDTR */
	idle = (huart6.RxEventType == HAL_UART_RXEVENT_IDLE) ? TRUE : FALSE;

	if (idle) u6_stat.rx++;				/* считаем пачки, а не HT/TC */
	u6_ring_process(idle);
#else
	uint8_t next;

	u6_stat.rx++;
	if (Size) u6_rx.last_tick = HAL_GetTick();

	if (Size == 0) {					/* IDLE без данных */
		uart6_rx_start();
		return;
	}

	/* Кадр, пришедший во время нашей передачи, - это эхо линии, а не ответ.
	   Приёмник трансивера обычно закрыт DE, но если аппаратно RE не связан
	   с DE, без этого отсева собственный кадр попал бы в разбор. */
	if (u6_tx.state == U6_TX_BUSY) {
		u6_stat.echo++;
		uart6_rx_start();
		return;
	}

	if (Size < 7) {
		u6_stat.sh++;
		uart6_rx_start();
		return;
	}

	if ((Size >= sizeof(u6_rx.buf)) || !is_correct_datalen(u6_rx.buf, Size)) {
		u6_stat.bad++;
		uart6_rx_start();
		return;
	}

	next = (uint8_t)((u6_rxq.head + 1U) % U6_RXQ_SLOTS);

	if (next != u6_rxq.tail) {
		u6_rxq.slot[u6_rxq.head].mux = (uint8_t)uart6_get_mux();
		u6_rxq.slot[u6_rxq.head].len = Size;
		memcpy(u6_rxq.slot[u6_rxq.head].data, u6_rx.buf, Size);
		u6_rxq.head = next;
		u6_stat.ok++;
	}
	else {
		u6_stat.ovf++;					/* очередь полна - кадр отброшен */
	}

	uart6_rx_start();					/* перевзвод на следующий кадр */
#endif /* U6_RX_DMA */
}



/* Поставить заявку на передачу. Ничего не передаёт и не ждёт: копирует кадр
   в статическую очередь, отправляет его главный цикл (uart6_tx_poll).
   Раньше здесь были HAL_Delay(до 50 мс) и блокирующий HAL_UART_Transmit -
   именно они останавливали весь главный цикл. */
void uart6_transmit(uart6_mux_t mux, uint8_t * packet, uint16_t packet_len)
{
	u6_txreq_t * r;
	uint8_t next, used;
	uint32_t c0, us;

	if (!packet || !packet_len) return;

	u6_dwt_init();
	c0 = DWT->CYCCNT;
	u6_stat.tx++;

	next = (uint8_t)((u6_txq.head + 1U) % U6_TXQ_SLOTS);

	if (next == u6_txq.tail) {
		u6_stat.drop++;						/* очередь полна */
	}
	else if (packet_len > MAX_UART6_PACKET_TX_SIZE) {
		u6_stat.drop++;						/* кадр не влезает в слот */
	}
	else {
		r = &u6_txq.req[u6_txq.head];
		r->mux = (uint8_t)mux;
		r->len = packet_len;
		r->tick = HAL_GetTick();
		memcpy(r->data, packet, packet_len);

		u6_txq.head = next;

		used = (uint8_t)((u6_txq.head + U6_TXQ_SLOTS - u6_txq.tail) % U6_TXQ_SLOTS);
		if (used > u6_stat.qmax) u6_stat.qmax = used;
	}

	us = u6_us_since(c0);
	u6_stat.blk += us;
	if (us > u6_stat.blkmax) u6_stat.blkmax = us;
}


/* Отправить следующую заявку, если линия свободна и выдержана пауза.
   Вызывается из главного цикла, не блокирует и ничего не ждёт. */
void uart6_tx_poll(void)
{
	u6_txreq_t * r;
	HAL_StatusTypeDef st;
	uint32_t waited;

	if (u6_tx.state == U6_TX_BUSY) {
		if (HAL_DiffTick(u6_tx.start_tick) < u6_tx.timeout_ms) return;

		/* Кадр не уложился в отведённое время: обрываем, живём дальше. */
		(void)HAL_UART_AbortTransmit(&huart6);
		PIN_CLR(UART_SAD_EN);
		u6_tx.started = TRUE;
		u6_tx.last_end_tick = HAL_GetTick();
		u6_tx.state = U6_TX_IDLE;
		u6_stat.tmo++;
	}

	if (u6_txq.tail == u6_txq.head) return;				/* заявок нет */

	if (u6_tx.started && (HAL_DiffTick(u6_tx.last_end_tick) < U6_TX_GAP_MS)) return;

#if U6_RX_DMA
	/* Байты могли прийти, но событие приёма ещё не сработало (IDLE будет в
	   конце кадра). Тогда позиция DMA уже сдвинулась - считаем линию занятой
	   и обновляем метку, иначе можно заговорить посреди чужого кадра. */
	if ((uint16_t)(U6_RIN_SIZE - __HAL_DMA_GET_COUNTER(&hdma_usart6_rx)) != u6_ring.old_pos) {
		u6_rx.last_tick = HAL_GetTick();
	}
#endif

	/* Линия только что принимала: пауза 5 мс мала, поэтому ждём тишины
	   U6_LINE_IDLE_MS после последнего принятого байта. Иначе можно начать
	   кадр поверх ответа панели, который ещё не договорил. */
	if ((u6_rx.last_tick != 0) &&
			(HAL_DiffTick(u6_rx.last_tick) < U6_LINE_IDLE_MS)) {
		if (!u6_rx.wl_counted) {
			u6_rx.wl_counted = TRUE;
			u6_stat.wline++;
		}
		return;
	}
	u6_rx.wl_counted = FALSE;

	r = &u6_txq.req[u6_txq.tail];

	waited = HAL_DiffTick(r->tick);
	if (waited > U6_GAP_WAIT_MS) {
		u6_stat.gap++;
		u6_stat.qw += waited;
	}

	uart6_set_mux((uart6_mux_t)r->mux);

	PIN_SET(UART_SAD_EN); //DE(tx) - active high, RE(rx) - active low

	u6_dwt_init();
	u6_tx.start_cyc = DWT->CYCCNT;
	u6_tx.start_tick = HAL_GetTick();
	u6_tx.timeout_ms = U6_TX_TMO_MS(r->len);
	u6_tx.mux = (uint8_t)r->mux;
	u6_tx.state = U6_TX_BUSY;

#if U6_TX_DMA
	st = HAL_UART_Transmit_DMA(&huart6, r->data, r->len);
#else
	st = HAL_UART_Transmit_IT(&huart6, r->data, r->len);
#endif

	if (st != HAL_OK) {
		PIN_CLR(UART_SAD_EN);
		u6_tx.started = TRUE;
		u6_tx.last_end_tick = HAL_GetTick();
		u6_tx.state = U6_TX_IDLE;
		u6_stat.err++;
	}
	else if ((r->len >= 7U) && (r->data[4] == PD_CMD_INFO_RES)) {
		/* Отдали панели состояние - засекаем, через сколько она пришлёт
		   следующий кадр (u6_diag.pend_addr). */
		u6_dwt_init();
		u6_diag.pend = TRUE;
		u6_diag.pend_addr = r->data[0];
		u6_diag.pend_cyc = DWT->CYCCNT;
	}

#if U6_TRACE
	if (u6_diag.printed < U6_TRACE_MAX) {
		u6_diag.printed++;
		ulog_fmt(CONM"T6(%d %d) ", (int)r->mux, (int)r->len);
		ulogmem(r->data, r->len, FALSE);
		ulog(CRLF);
	}
#endif

	u6_txq.tail = (uint8_t)((u6_txq.tail + 1U) % U6_TXQ_SLOTS);
}


/* Ошибки линии USART6 (ORE/FE/NE). После ошибки приём уже мёртв, а колбэков
   больше не будет: сдвигаем метку здоровья в прошлое, чтобы сторож перевзвёл
   приём на ближайшем проходе главного цикла. */
void uart6_error_cb(void)
{
	u6_stat.lin++;

	/* После ошибки линии приём уже мёртв, а колбэков больше не будет:
	   помечаем его сломанным "давно", чтобы сторож перевзвёл приём
	   на ближайшей проверке. */
	u6_rx.bad = TRUE;
	u6_rx.bad_tick = HAL_GetTick() - U6_RX_WD_MS;
}



void uart6_transmit_piv(uart6_mux_t mux, uint8_t daddr, uint8_t saddr, uint8_t cmd, uint8_t * cmd_data, uint16_t cmd_data_len)
{
	uint16_t len;
	uint8_t buf[MAX_PACKET_SIZE];

	len = create_piv_packet_cmd(buf, daddr, saddr, cmd, cmd_data, cmd_data_len);
	uart6_transmit(mux, buf, len);
}


/* Опрос ПД: расписание слотов «канал + адрес», по U6_PD_SLOT_MS на слот.
   Внутри канала адреса идут по порядку, затем канал меняется:

     слот 0 .. n-1    - P1C, адреса addrs[0..n-1]
     слот n .. 2n-1   - P2C, адреса addrs[0..n-1]

   Полный цикл = 2*n*U6_PD_SLOT_MS (один ПД - 800 мс, два - 1,6 с).
   Пока поддерживаем до двух ПД: больше требует правки настроек и веба. */
#define U6_PD_SLOT_MS	400U	/* длительность слота, мс */
#define U6_PD_SLOT_TICKS	8U	/* столько тиков по 50 мс на слот */
#define U6_PD_MAX		2U		/* сколько ПД поддерживаем сейчас */

static struct {
	uint8_t     addrs[U6_PD_MAX];	/* адреса опрашиваемых ПД */
	uint8_t     n;					/* сколько их */
	uint16_t    slot;				/* номер слота в цикле */
	uint8_t     send_addr;			/* адрес текущего слота */
	uart6_mux_t cur_ch;				/* канал текущего слота */
	uint32_t    rcv_tick[4][3];		/* [канал][адрес] = когда слышали */
} u6_pd = { { 0 }, 0, 0, 1, UART6_MUX_P1C, { { 0 } } };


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
		u6_rx_bad_dump(packet, packet_len, packet_len, mux);
		return;
	}

	/* Кадр от панели: запоминаем момент для замера пути до индикации. */
	if ((mux == UART6_MUX_P1C) || (mux == UART6_MUX_P2C)) {
		u6_diag.pd_tick = HAL_GetTick();
	}

	u6_diag.last_rx_tick = HAL_GetTick();

	/* Ответ на наш INFO_RES: пришёл следующий кадр от того же адреса.
	   Меряем в микросекундах по CYCCNT. */
	if (u6_diag.pend && (packet[1] == u6_diag.pend_addr)) {
		uint32_t us;

		u6_dwt_init();
		us = u6_us_since(u6_diag.pend_cyc);

		u6_diag.pend = FALSE;
		u6_diag.ans_n++;
		u6_diag.ans_sum_us += us;
		if (us > u6_diag.ans_max_us) u6_diag.ans_max_us = us;
	}

#if U6_TRACE
	if (u6_diag.printed < U6_TRACE_MAX) {
		u6_diag.printed++;
		ulog_fmt(CONM"R6(%d %d) cmd=0x%02x dt=%lu ms"CRLF,
				(int)mux, (int)packet_len, (unsigned int)packet[4],
				(unsigned long)HAL_DiffTick(u6_diag.last_query_tick));
	}
#endif

	switch (mux) {
		case UART6_MUX_P1C:
			//pd_rcv(UART6_MUX_P1C, packet, packet_len);
			cm4core_pd_rcv(packet, packet_len);
			/* packet[1] - адрес источника; индексируем только известные 1/2,
			   иначе запись уходит за границу u6_pd.rcv_tick[4][3] */
			if ((packet[1] >= 1) && (packet[1] <= 2)) {
				u6_pd.rcv_tick[UART6_MUX_P1C][packet[1]] = HAL_GetTick();
			}
		break;
		case UART6_MUX_EXT_AMP:
			um_rcv(packet, packet_len);
		break;
		case UART6_MUX_P2C:
			//pd_rcv(UART6_MUX_P2C, packet, packet_len);
			cm4core_pd_rcv(packet, packet_len);
			if ((packet[1] >= 1) && (packet[1] <= 2)) {
				u6_pd.rcv_tick[UART6_MUX_P2C][packet[1]] = HAL_GetTick();
			}
		break;
		case UART6_MUX_TMP:
		break;
		default: break;
	}


}

/* Команда на перерисовку линий вернулась из CM7 - отмечаем задержку от
   последнего кадра панели. */
void uart6_led_paint_mark(void)
{
	uint32_t dt;

	if (u6_diag.pd_tick == 0) return;

	dt = HAL_DiffTick(u6_diag.pd_tick);

	u6_diag.led_n++;
	u6_diag.led_sum += dt;
	if (dt > u6_diag.led_max) u6_diag.led_max = dt;
}

void uart6_transmit_to_pd_nomux(uint8_t * packet, uint16_t packet_len)
{
	if (!packet || !packet_len) return;

	/* Отвечаем в канал текущего слота: ветка линии должна быть той же, через
	   которую идёт обмен с панелью. Выбор «по свежести приёма» больше не
	   нужен - линия одна, а расписание задаёт u6_pd.cur_ch. */
	uart6_transmit(u6_pd.cur_ch, packet, packet_len);
}

/* Разобрать один принятый кадр из статической очереди. */
void uart6_task_data(void)
{
	u6_rxslot_t * s;

	if (u6_rxq.tail == u6_rxq.head) return;			/* очередь пуста */

	s = &u6_rxq.slot[u6_rxq.tail];

	uart6_rcv(s->mux, s->data, s->len);

	u6_rxq.tail = (uint8_t)((u6_rxq.tail + 1U) % U6_RXQ_SLOTS);
}


void uart6_task_rx(void)
{
	uart6_task_data();
}


void pd_asnd_query(void)
{
	uint8_t n, ch_idx, addr_idx;
	uint8_t info_req[MAX_PACKET_SIZE];
	uint16_t info_len;

	/* Список адресов из настройки: пока не больше двух ПД. */
	n = 0;
	switch (setting.pd_count) {
		case 1: u6_pd.addrs[0] = 1; n = 1; break;			//только ПД1
		case 2: u6_pd.addrs[0] = 2; n = 1; break;			//только ПД2
		case 3: u6_pd.addrs[0] = 1; u6_pd.addrs[1] = 2; n = 2; break;	//ПД1 и ПД2
		default: n = 0; break;								//ПД нет
	}
	u6_pd.n = n;

	if (n == 0) {
		u6_pd.slot = 0;
		return;
	}

	/* Настройка могла измениться - держим слот в пределах цикла. */
	if (u6_pd.slot >= (uint16_t)(2U * n)) u6_pd.slot = 0;

	ch_idx = (uint8_t)(u6_pd.slot / n);			/* 0 - P1C, 1 - P2C */
	addr_idx = (uint8_t)(u6_pd.slot % n);

	u6_pd.cur_ch = (ch_idx == 0U ? UART6_MUX_P1C : UART6_MUX_P2C);
	u6_pd.send_addr = u6_pd.addrs[addr_idx];

	/* Запроса 0x55 больше нет: в каждом слоте сразу отдаём состояние.
	   Синтезируем кадр INFO от имени панели и отдаём его в CM7 - там
	   срабатывает тот же код, что и на принятый 0x40 (pd_rcv: case
	   PD_CMD_INFO), и в очередь встаёт готовый INFO_RES для этой панели. */
	info_len = create_piv_packet_cmd(info_req, setting.uart_local_addr,
			u6_pd.send_addr, PD_CMD_INFO, NULL, 0);
	cm4core_pd_rcv(info_req, info_len);

	/* Контроль связи по молчанию здесь невозможен: запросов больше нет, и в
	   простое панель ничего не шлёт. FAULT_PD_CON_x / FAULT_PD_RING не
	   выставляем - вернём, когда появится штатный признак присутствия. */
	u6_diag.last_query_tick = HAL_GetTick();

	/* Следующий слот. */
	u6_pd.slot++;
	if (u6_pd.slot >= (uint16_t)(2U * n)) u6_pd.slot = 0;
}

//раз в 50 мс
void uart6_task_tx(void)
{


	if (u6_task.tick < 80) u6_task.tick++;
	else {
		u6_task.tick = 0;
		return;
	}

	/* Слот опроса ПД: U6_PD_SLOT_TICKS тиков по 50 мс. */
	if ((u6_task.tick % U6_PD_SLOT_TICKS) == 0) {
		pd_asnd_query();
	}

	if (u6_task.tick >= 80) { //4 сек
		u6_print_stat();
		um_snd_query();
	}

}
