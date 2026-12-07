#pragma once
#include <stdint.h>
/* Start hart 1 (held in reset by ESP-IDF's single-core mode) at entry, in M-mode. */
void hart1_start(uint32_t entry);
extern volatile uint32_t hart1_mark[36];
uint32_t hart1_apm_reg(uint32_t off);
