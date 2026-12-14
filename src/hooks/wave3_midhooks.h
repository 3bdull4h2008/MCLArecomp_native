#pragma once

#include "ppc_context.h"

#include <cstdint>

void mcla_menu_capture_continue(PPCRegister tabNode);

bool mcla_menu_enable_save(PPCContext& ctx, uint8_t* base);

bool mcla_menu_click(PPCContext& ctx, uint8_t* base, PPCRegister node);

bool mcla_menu_cancel(PPCContext& ctx, uint8_t* base);

bool mcla_menu_null_table_guard(PPCRegister table);

bool mcla_menu_list_vtable_guard(PPCRegister list);

extern uint32_t g_wave3_blurObj;
extern uint32_t g_wave3_savedTintFade;
extern uint32_t g_wave3_savedDesatScale;
