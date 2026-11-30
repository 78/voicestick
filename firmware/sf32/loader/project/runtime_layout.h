#pragma once
#include "ptab.h"
#include "flash_layout.h"
extern const struct vs_layout *board_layout;
bool layout_writable(uint32_t address, uint32_t length);
