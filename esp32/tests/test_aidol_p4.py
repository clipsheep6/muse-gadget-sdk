# Copyright (c) 2026 butter
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
from pathlib import Path
import unittest

ROOT = Path(__file__).resolve().parents[1]

class AidolBoard(unittest.TestCase):
    def test_board(self):
        src = (ROOT / 'components/muse/boards/board_aidol_p4.c').read_text()
        src += (ROOT / "components/muse/boards/aidol_audio.h").read_text()
        for token in ['s3_216_afe_mic_read', 'esp_lcd_new_panel_dpi', 'esp_lcd_touch_new_i2c_cst816s', 'GPIO_NUM_47', 'GPIO_NUM_21', 'es7210_codec_new', '.round = true']:
            self.assertIn(token, src)
        for token in ['muse_pmu_', 'bsp_', 'spi_bus_initialize']:
            self.assertNotIn(token, src)

    def test_profile(self):
        cfg = (ROOT / 'devices/sdkconfig.muse-aidol-p4').read_text().splitlines()
        for entry in ['ESP32P4_SELECTS_REV_LESS_V3=y','MUSE_BOARD_AIDOL_P4=y','ESP_HOSTED_SDIO_SLOT_1=y','ESP_HOSTED_SDIO_GPIO_RESET_SLAVE=54','MUSE_SETTINGS_PRODUCT=y','MUSE_REALTIME_VOICE=y']:
            self.assertIn('CONFIG_' + entry, cfg)

    def test_buzz_hook_wired(self):
        # The coin motor (MOTOR net, GPIO46, active-high SS8050 switch) is wired
        # to the board's buzz hook, non-blocking via a one-shot FreeRTOS timer.
        src = (ROOT / 'components/muse/boards/board_aidol_p4.c').read_text()
        for token in ['.buzz = buzz', 'GPIO_NUM_46', 'xTimerCreate', 'xTimerChangePeriod',
                      'xTimerStop', 'gpio_set_level(MOTOR_GPIO, 0)', 'gpio_set_level(MOTOR_GPIO, 1)']:
            self.assertIn(token, src)
        # ms <= 0 turns it off at once; a buzz is capped so the motor can't stick.
        self.assertIn('if (ms <= 0)', src)
        self.assertIn('if (ms > 500)', src)

if __name__ == '__main__':
    unittest.main()
