#pragma once
#include <stdint.h>
extern uint8_t hwreg[0x10000];
uint32_t hw_get(uint32_t off, int size);
void hw_set(uint32_t off, int size, uint32_t v);
uint32_t hw_read(uint32_t off, int size);
void hw_write(uint32_t off, int size, uint32_t v);
void mem_init(void);
