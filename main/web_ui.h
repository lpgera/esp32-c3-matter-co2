#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start the server. Idempotent: later calls are no-ops once it is running, so
 * this can be called from every address-assignment event.
 *
 * Must not be called before the network interface is up.
 */
esp_err_t web_ui_start(void);

#ifdef __cplusplus
}
#endif
