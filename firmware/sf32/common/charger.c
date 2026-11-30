#include "drv_io.h"

/* PA11 is BQ25185 /CE on both VoiceStick revisions. The LCD reference
 * board uses it as an active-high flash supply. */
void BSP_PowerUpCustom(bool is_deep_sleep)
{
    (void)is_deep_sleep;
    BSP_GPIO_Set(11, 0, 1);
}

void BSP_PowerDownCustom(int coreid, bool is_deep_sleep)
{
    (void)coreid;
    (void)is_deep_sleep;
    /* Keep /CE low while the MCU sleeps. */
}
