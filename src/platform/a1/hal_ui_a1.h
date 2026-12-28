/* SPDX-License-Identifier: GPL-3.0-or-later */
/* hal_ui_a1.h — what the A1's HAL tells its UI layer. */
#ifndef HAL_UI_A1_H
#define HAL_UI_A1_H

/* The output has another mode (vde_set_mode): the whole UI into its new
 * buffers now, not when something on it next changes. The UI's thread. */
void ui_a1_mode_changed(void);

#endif /* HAL_UI_A1_H */
