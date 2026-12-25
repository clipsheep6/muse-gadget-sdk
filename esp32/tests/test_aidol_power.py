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
"""Exercise the CW2015 driver with a simulated LP I2C controller."""
from pathlib import Path
import subprocess
import tempfile
import unittest

BOARD = Path(__file__).resolve().parents[1] / 'components/muse/boards'
HARNESS = r'''
#include <stdint.h>
#include <stdbool.h>
#include <assert.h>
#include <stdio.h>
static int64_t now=1;
static int64_t esp_timer_get_time(void){return now;}
#define esp_err_to_name(e) ("error")
#define ESP_LOGW(tag,...) do { (void)(tag); fprintf(stderr,__VA_ARGS__); fputc(10,stderr); } while(0)
#define ESP_LOGI(tag,...) do { (void)(tag); } while(0)
static int zero_burst, fail_reg, diagnostics, words, writes;
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 1
#define ESP_ERR_INVALID_RESPONSE 2
#define ESP_SLEEP_WAKEUP_TIMER 3
#define LP_I2C_NUM_0 2
#define LP_I2C_SCLK_DEFAULT 0
#define I2C_ADDR_BIT_LEN_7 0
#define pdMS_TO_TICKS(x) (x)
typedef int esp_err_t;
typedef void *i2c_master_bus_handle_t, *i2c_master_dev_handle_t;
typedef struct {int i2c_port,sda_io_num,scl_io_num,lp_source_clk,glitch_ignore_cnt;
    struct {bool enable_internal_pullup;} flags;} i2c_master_bus_config_t;
typedef struct {int dev_addr_length,device_address,scl_speed_hz;} i2c_device_config_t;
typedef struct {int battery_mv,battery_pct;bool unknown,usb,charging;} muse_power_t;
static int mv=3800, pct=70, error, wake, slept, timer, glitch;
static uint64_t last_timer;
static int key_level=1;
#define RTC_DATA_ATTR
#define GPIO_MODE_INPUT 1
#define GPIO_PULLUP_ONLY 2
static void gpio_set_direction(int g,int m){(void)g;(void)m;}
static void gpio_set_pull_mode(int g,int m){(void)g;(void)m;}
static int gpio_get_level(int g){assert(g==47);return key_level;}
static int wdt_enabled;
static int esp_sleep_get_wakeup_cause(void){return wake;}
static int esp_sleep_enable_timer_wakeup(uint64_t t){assert(t==3000000||t==120000000);last_timer=t;timer++;return 0;}
static void esp_deep_sleep_start(void){assert(!wdt_enabled);slept++;}
static void vTaskDelay(int ms){assert(ms==10||ms==20||ms==50||ms==100);if(ms==50&&glitch)mv=3800;}
static int i2c_new_master_bus(const i2c_master_bus_config_t *c,void **b){
    assert(c->i2c_port==2 && c->sda_io_num==2 && c->scl_io_num==3);*b=&mv;return 0;}
static int i2c_master_bus_add_device(void *b,const i2c_device_config_t *c,void **dev){
    assert(b==&mv && c->device_address==0x62);*dev=&pct;return 0;}
static int i2c_master_transmit(void *dev,const uint8_t *buf,int n,int timeout){
    assert(dev==&pct && n==2 && timeout==30);(void)buf;writes++;return 0;}
static int i2c_master_transmit_receive(void *dev,const uint8_t *reg,int len,uint8_t *out,int n,int timeout){
    assert(dev==&pct && len==1 && timeout==30);
    if (n==1) {assert(*reg==0||*reg==8||*reg==10);diagnostics++;*out=*reg==0?0x73:(*reg==10?0xc0:0x00);return 0;}
    assert((n==4 && *reg==2) || (n==2 && (*reg==2 || *reg==4)));
    if(n==2)words++;
    if(*reg==fail_reg)return 7;
    unsigned raw=(mv*1000+152)/305;
    if(n==4 && zero_burst){out[0]=out[1]=out[2]=out[3]=0;return 0;}
    if(*reg==2){out[0]=raw>>8;out[1]=raw;}
    if(n==4 || *reg==4){out[n-2]=pct;out[n-1]=0;}
    return error;}
/* RTC watchdog (hal/wdt_hal.h, soc/rtc.h) faked: record the lifecycle so the test
 * can prove preflight arms it, feeds it, and disarms it before any deep sleep. */
typedef struct { int inst; void *rwdt_dev; } wdt_hal_context_t;
typedef enum { WDT_RWDT } wdt_inst_t;
typedef enum { WDT_STAGE0 } wdt_stage_t;
typedef enum { WDT_STAGE_ACTION_RESET_SYSTEM } wdt_stage_action_t;
#define RWDT_HAL_CONTEXT_DEFAULT() { .inst = WDT_RWDT, .rwdt_dev = (void*)0 }
static int wdt_init, wdt_enable, wdt_disable, wdt_feed, wdt_config;
static uint32_t slow_hz = 136000;
static uint32_t rtc_clk_slow_freq_get_hz(void){return slow_hz;}
static void wdt_hal_init(wdt_hal_context_t *h,wdt_inst_t i,uint32_t p,bool intr){(void)h;(void)i;(void)p;(void)intr;wdt_init++;}
static void wdt_hal_write_protect_disable(wdt_hal_context_t *h){(void)h;}
static void wdt_hal_write_protect_enable(wdt_hal_context_t *h){(void)h;}
static void wdt_hal_config_stage(wdt_hal_context_t *h,wdt_stage_t s,uint32_t t,wdt_stage_action_t a){(void)h;(void)s;(void)a;wdt_config++;assert(t>0);}
static void wdt_hal_enable(wdt_hal_context_t *h){(void)h;wdt_enable++;wdt_enabled=1;}
static void wdt_hal_disable(wdt_hal_context_t *h){(void)h;wdt_disable++;wdt_enabled=0;}
static void wdt_hal_feed(wdt_hal_context_t *h){(void)h;wdt_feed++;assert(wdt_enabled);}
#include "aidol_power.c"
int main(void){
    muse_power_t p;
    assert(!aidol_power_read(&p) && p.battery_mv==3800 && p.battery_pct==70 && !p.usb && !p.charging);
    assert(!words && writes>=64);zero_burst=1;
    assert(!aidol_power_read(&p) && p.battery_mv==3800 && p.battery_pct==70 && words==2);
    fail_reg=4;assert(aidol_power_read(&p)==7 && p.unknown && p.battery_pct==-1);
    fail_reg=0;zero_burst=0;pct=0;assert(!aidol_power_read(&p) && !p.unknown && !p.battery_pct);
    mv=0;now+=60000000;aidol_power_preflight();assert(!slept && diagnostics==5);
    /* An implausible sample clears gauge_inited, so this read re-runs the
     * wake+profile init (its VERSION and CONFIG reads: diagnostics 5 -> 7). */
    assert(aidol_power_read(&p)==ESP_ERR_INVALID_RESPONSE && p.unknown && diagnostics==7);
    mv=3800;pct=70;
    error=1;aidol_power_preflight();assert(aidol_power_read(&p) && p.unknown);error=0;
    pct=255;assert(aidol_power_read(&p) && p.unknown);pct=4;
    mv=0;aidol_power_preflight();assert(!slept);
    mv=3290;glitch=1;aidol_power_preflight();assert(!slept);glitch=0;
    mv=3300;aidol_power_preflight();assert(slept==1 && timer==1);
    wake=3;mv=3599;aidol_power_preflight();assert(slept==2 && timer==2);
    mv=3600;aidol_power_preflight();assert(slept==2);
    /* A person's off keeps a 3 s recheck cadence for the first minute and
     * boots on a held key; a low-battery off keeps 120 s and self-recovers. */
    aidol_power_off();assert(timer==3 && slept==3 && last_timer==3000000);
    aidol_power_off();assert(timer==4 && slept==4 && last_timer==3000000);
    wake=3;mv=3800;key_level=1;
    for (int i=0;i<19;++i) { aidol_power_preflight(); assert(last_timer==3000000); }
    aidol_power_preflight();assert(last_timer==120000000);   /* past the fast minute */
    key_level=0;aidol_power_preflight();assert(slept==24);   /* held key boots */
    key_level=1;
    aidol_power_off_low_battery();assert(last_timer==120000000);
    wake=3;mv=3600;aidol_power_preflight();assert(slept==25); /* charge recovery boots without a key */

    /* RTC-WDT supervision of the preflight recheck (d92 item 2): armed and fed
     * for the check, disarmed before a normal boot continues or a deep sleep. */
    wdt_init=wdt_enable=wdt_disable=wdt_feed=wdt_config=0;
    mv=3800;pct=70;wake=0;
    aidol_power_preflight();                 /* healthy cell: returns on the first read */
    assert(wdt_enable==1 && wdt_disable==1 && wdt_config==1 && wdt_feed>=1 && !wdt_enabled);
    mv=3300;                                 /* low cell: disarm, then deep-sleep (stub asserts WDT off) */
    int slept_before=slept;
    aidol_power_preflight();
    assert(slept==slept_before+1 && !wdt_enabled);
    slow_hz=0;                               /* unknown slow clock: fall back to the RC default, still supervise */
    wdt_enable=0;mv=3800;
    aidol_power_preflight();
    assert(wdt_enable==1 && !wdt_enabled);
    slow_hz=136000;
}
'''


class GaugeTest(unittest.TestCase):
    def test_power(self):
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            for header in ['driver/i2c_master.h', 'driver/gpio.h', 'esp_attr.h', 'esp_log.h', 'esp_timer.h', 'esp_sleep.h', 'esp_err.h', 'muse_state.h',
                           'freertos/FreeRTOS.h', 'freertos/task.h', 'hal/wdt_hal.h', 'soc/rtc.h']:
                (d/header).parent.mkdir(exist_ok=True)
                (d/header).touch()
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror', '-I', tmp, '-I', str(BOARD),
                            '-x', 'c', '-', '-o', 'gauge'], cwd=d, input=HARNESS, text=True, check=True)
            subprocess.run([str(d/'gauge')], check=True, cwd=d)


if __name__ == '__main__':
    unittest.main()
