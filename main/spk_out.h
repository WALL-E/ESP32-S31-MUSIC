#pragma once

#include <stdbool.h>

/* Onboard mono speaker fallback (ESP32-S31-Function-CoreBoard-1):
 * ES8311 codec (I2C + I2S) -> NS4150B class-D PA -> speaker output port.
 *
 * While no Bluetooth speaker is connected the player is routed to this
 * onboard speaker so music keeps playing; as soon as an A2DP link is up the
 * output switches to Bluetooth and the PA is shut down. */
void spk_out_init(void);

/* True when the ES8311 codec was found and initialised successfully. */
bool spk_out_is_ready(void);

/* True while the onboard speaker is actively outputting PCM. */
bool spk_out_is_active(void);

/* Stop the onboard output and wait until its task has parked (called before
   an A2DP stream is started so only one consumer pulls from the PCM ring). */
void spk_out_pause(void);
