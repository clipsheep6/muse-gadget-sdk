#pragma once
#include "driver/i2c_master.h"

#define I2S_MCLK GPIO_NUM_13
#define I2S_BCLK GPIO_NUM_12
#define I2S_WS GPIO_NUM_10
#define I2S_DOUT GPIO_NUM_9        /* to the ES8311 */
#define I2S_DIN GPIO_NUM_11        /* from the ES7210's SDOUT1 */
#define PA_EN GPIO_NUM_21

i2c_master_bus_handle_t aidol_codec_bus(void);
