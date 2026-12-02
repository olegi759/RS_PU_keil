/*
 * pu_full_info.h
 *
 * Полный снимок состояния ПУ. Живёт в разделяемой памяти SRAM4
 * (см. shared_memory.h, поле sm->pu).
 *
 * Правило доступа: каждое поле пишет РОВНО ОДНО ядро, второе ядро
 * только читает. Поэтому блокировки не нужны:
 *   CM4: pu_id, active_zones_mask, faults[], magic (при инициализации CM7)
 *   CM7: pu_mode, active_inputs_mask, automation_disabled_mask,
 *        outputs_disabled_mask, magic (инициализация)
 *
 * Все 32-битные поля выровнены по 4 байта -> запись/чтение атомарны.
 * Строгая согласованность полей между собой не требуется: каждое поле
 * в любой момент содержит либо старое, либо новое значение.
 */

#ifndef COMMON_PU_FULL_INFO_H_
#define COMMON_PU_FULL_INFO_H_

#include <stdint.h>

/* MAX_FAULTS (common.h) = 128 кодов -> 16 байт битовой карты.
   Совпадение с MAX_FAULTS/8 проверяется при компиляции в common.c. */
#define PU_FULL_INFO_FAULTS_BYTES   16

/* Метка инициализированной области ('PUF1'). */
#define PU_FULL_INFO_MAGIC          0x50554631UL

typedef struct _pu_full_info {
	uint8_t  pu_id;                      /* 1..25 (= uart_local_addr/10); пишет CM4 */
	uint8_t  reserved[3];                /* выравнивание до 4 байт, не использовать */

	uint32_t pu_mode;                    /* pu_mode_t, фактически действующий режим; пишет CM7 */
	uint32_t active_inputs_mask;         /* сработавшие тревожные входы (бит N-1 = вход N); пишет CM7 */
	uint32_t active_zones_mask;          /* фактически включённые линии оповещения (ушли на МКК); пишет CM4 */
	uint8_t  faults[PU_FULL_INFO_FAULTS_BYTES]; /* битовая карта ошибок (аналог faults[]); пишет CM4 */
	uint32_t automation_disabled_mask;   /* «АВТОМАТИКА ОТКЛЮЧЕНА»: линии, которым запрещено включаться на МКК; пишет CM7 */
	uint32_t outputs_disabled_mask;      /* «ОТКЛЮЧЕНИЕ»: входы, сигнал которых игнорируется; пишет CM7 */
	uint32_t magic;                      /* PU_FULL_INFO_MAGIC; пишет CM7 при инициализации */
} pu_full_info_t;

/*
 * Доступ без блокировок: возвращает указатель на разделяемую структуру.
 * Читать можно с любого ядра в любой момент. Поля, которые пишет другое
 * ядро, могут обновиться сразу после вызова, поэтому снимок не «замораживается».
 * Если нужен цельный снимок для длительной обработки — скопируйте нужные поля
 * в локальную переменную сразу после вызова.
 */
const pu_full_info_t * get_pu_full_info(void);

#endif /* COMMON_PU_FULL_INFO_H_ */
