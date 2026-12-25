#pragma once
#include "esp_err.h"
#include "muse_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AIDOL_POWER_SDA 2
#define AIDOL_POWER_SCL 3
#define AIDOL_POWER_LOW_MV 3300
#define AIDOL_POWER_WAKE_MV 3600

esp_err_t aidol_power_read(muse_power_t *out);
void aidol_power_preflight(void);
esp_err_t aidol_power_off(void);

#ifdef __cplusplus
}
#endif
