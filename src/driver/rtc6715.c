#include "rtc6715.h"

#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

#include <log/log.h>

#include "../core/common.hh"
#include "../core/defines.h"
#include "driver/dm5680.h"
#include "driver/gpio.h"
#include "gpadc.h"
#include "i2c.h"

#include "../core/settings.h"
#include "app_state.h"
#include "ui/page_common.h"

#if defined(HDZBOXPRO) || defined(HDZGOGGLE2)

static void MM_Write(uint8_t addr, uint32_t dat) {
    uint8_t val;
#if defined(HDZBOXPRO)
    // spi_addr
    I2C_Write(ADDR_FPGA, 0xa1, addr);
    // spi_wdat
    val = dat & 0xFF;
    I2C_Write(ADDR_FPGA, 0xa2, val);
    val = (dat >> 8) & 0xFF;
    I2C_Write(ADDR_FPGA, 0xa3, val);
    val = (dat >> 16) & 0xFF;
    I2C_Write(ADDR_FPGA, 0xa4, val);
    // wrte cmd
    I2C_Write(ADDR_FPGA, 0xa0, 0x01);
#elif defined(HDZGOGGLE2)
    // spi_addr
    I2C_Write(ADDR_FPGA, 0xb1, addr);

    // spi_wdat
    val = dat & 0xFF;
    I2C_Write(ADDR_FPGA, 0xb2, val);
    val = (dat >> 8) & 0xFF;
    I2C_Write(ADDR_FPGA, 0xb3, val);
    val = (dat >> 16) & 0xFF;
    I2C_Write(ADDR_FPGA, 0xb4, val);

    // write cmd
    I2C_Write(ADDR_FPGA, 0xb0, 0x01);
#endif
    // LOGI("MM_Write 0x%02x: 0x%06x", addr, dat);
    usleep(10000);
}

static uint32_t MM_Read(uint8_t addr) {
    uint32_t val = 0;
#if defined(HDZBOXPRO)
    ;
#elif defined(HDZGOGGLE2)
    // spi_addr
    I2C_Write(ADDR_FPGA, 0xb1, addr);
    // read cmd
    I2C_Write(ADDR_FPGA, 0xb0, 0x02);

    usleep(10000);

    // spi_rdat
    val = ((uint32_t)I2C_Read(ADDR_FPGA, 0xb5)) << 0;
    val |= ((uint32_t)I2C_Read(ADDR_FPGA, 0xb6)) << 8;
    val |= ((uint32_t)I2C_Read(ADDR_FPGA, 0xb7)) << 16;
#endif
    // LOGI("MM_Read 0x%02x:0x%06x", addr, val);
    return val;
}

static void MM_Write2(uint8_t addr, uint32_t dat) {
    LOGI("MM_Write2 %d: 0x%08x", addr, dat);
    dat &= 0x7FFFFFF;
    dat |= (((uint32_t)addr) << 28);

    uint8_t val;
    val = dat & 0xFF;
    I2C_Write(ADDR_FPGA, 0xb1, val);
    val = (dat >> 8) & 0xFF;
    I2C_Write(ADDR_FPGA, 0xb2, val);
    val = (dat >> 16) & 0xFF;
    I2C_Write(ADDR_FPGA, 0xb3, val);
    val = (dat >> 24) & 0xFF;
    I2C_Write(ADDR_FPGA, 0xb4, val);

    I2C_Write(ADDR_FPGA, 0xb0, 0x80);

    usleep(10000);
}

static void rtc6715_power(bool is_on) {
#if defined(HDZBOXPRO)
    gpio_set(GPIO_RTC6715_ON, is_on);
#elif defined(HDZGOGGLE2)
    DM5680_InternalAnalog_Power(is_on);
#endif

    if (is_on) {
        usleep(200 * 1000); // wait for power stable
    }
    LOGI("RTC6715 power %s", is_on ? "on" : "off");
}

static void rtc6715_check_hw_ver() {
#if defined(HDZGOGGLE2)
    rtc6715_power(1);
    if (MM_Read(0x00) == 0x08)
        rtc6715.hw_ver = 0;
    else
        rtc6715.hw_ver = 1;
    rtc6715_power(0);
    LOGI("rtc6715 hw_ver:%d", rtc6715.hw_ver);
#endif
}

static void rtc6715_audio(bool is_on) {
    uint32_t audio_val[2] = {0x10df3, 0x10c13};

    if (rtc6715.hw_ver != 0)
        return;

    MM_Write(0x0a, audio_val[is_on]);
    // MM_Read(0x0a);
    LOGI("RTC6715 audio %s", is_on ? "on" : "off");
}

static void rtc6715_init(bool power_on, bool audio_on) {

    gpadc_on(power_on);
    rtc6715_power(power_on);
    rtc6715_audio(audio_on);
}

static void rtc6715_set_ch(int ch) {
    const uint32_t tab[48] = {
        0x2a05, 0x299b, 0x2991, 0x2987, 0x291d, 0x2913, 0x2909, 0x289f, // band A
        0x2903, 0x290c, 0x2916, 0x291f, 0x2989, 0x2992, 0x299c, 0x2a05, // band B
        0x2895, 0x288b, 0x2881, 0x2817, 0x2a0f, 0x2a19, 0x2a83, 0x2a8d, // band E
        0x2906, 0x2910, 0x291a, 0x2984, 0x298e, 0x2998, 0x2a02, 0x2a0c, // band F
        0x281d, 0x2890, 0x2902, 0x2915, 0x2987, 0x299a, 0x2a0c, 0x2a1f, // band R
        0x2609, 0x261c, 0x268e, 0x2701, 0x2713, 0x2786, 0x2798, 0x280b  // band L
    };

    MM_Write(0x00, 0x08);
    MM_Write(0x01, tab[ch]);

    LOGI("Set_RTC6715: %d", (uint16_t)ch);
}

static void dm5808_set_ch(int ch) {
    const uint16_t freq_table[48] = {
        5865, 5845, 5825, 5805, 5785, 5765, 5745, 5725, // A
        5733, 5752, 5771, 5790, 5809, 5828, 5847, 5866, // B
        5705, 5685, 5665, 5645, 5885, 5905, 5925, 5945, // E
        5740, 5760, 5780, 5800, 5820, 5840, 5860, 5880, // F
        5658, 5695, 5732, 5769, 5806, 5843, 5880, 5917, // R
        5362, 5399, 5436, 5473, 5510, 5547, 5584, 5621  // L
    };
    uint32_t freq_khz = (uint32_t)freq_table[ch] * 1000;
    if (freq_khz < 480000)
        return;
    uint32_t lo_freq_khz = freq_khz - 480000;

    // reg0
    uint32_t int_data_reg0;     // 11b
    uint32_t fsk_sw = 0;        // 1b
    uint32_t en_cp = 1;         // 1b
    uint32_t spi_or_afc = 1;    // 1b
    uint32_t cp_sw_ioff = 4;    // 5b
    uint32_t cp_sw_500 = 2;     // 4b
    uint32_t iup_offset_en = 0; // 1b
    uint32_t idn_offset_en = 0; // 1b
    uint32_t pfd_dly_int = 0;   // 2b

    // reg1
    uint32_t frac_data_reg1; // 24b
    uint32_t conrt3b = 1;    // 3b

    // reg8
    uint32_t mode = 65536;   // 25b
    uint32_t pfd_in_int = 0; // 2b

    // reg9
    uint32_t fref_div = 1;        // 8b
    uint32_t i_offset = 0;        // 4b
    uint32_t f2div_sw = 1;        // 1b
    uint32_t sw_rfdiv_buffin = 2; // 2b
    uint32_t rfdiv45_cap_sw = 1;  // 1b
    uint32_t sw_rfdiv_en = 3;     // 2b
    uint32_t lfsr_sel = 1;        // 2b
    uint32_t lk_sw = 0;           // 1b
    uint32_t muxout = 1;          // 3b

    // reg10
    uint32_t vco_currt = 2;           // 2b
    uint32_t vco_sel;                 // 3b
    uint32_t spi_vco = 16;            // 5b
    uint32_t vco_div;                 // 3b
    uint32_t en_buff_power = 2;       // 2b
    uint32_t afc_vcon_inchip_en2 = 0; // 1b
    uint32_t afc_vcon_inchip_en1 = 0; // 1b
    uint32_t afc_vcon_inchip_en0 = 1; // 1b
    uint32_t vco_vcon_inchip_en = 1;  // 1b
    uint32_t vcobuff_inamp_en = 0;    // 1b
    uint32_t sw_vco_buffin = 2;       // 2b
    uint32_t rfdiv_inamp_en = 0;      // 1b

    // reg11
    uint32_t lpf_c2 = 3;               // 3b
    uint32_t lpf_c1 = 3;               // 3b
    uint32_t lpf_r1 = 2;               // 3b
    uint32_t v480m_div1_en = 0;        // 1b
    uint32_t v480m_out_en = 1;         // 1b
    uint32_t vtune_out_en = 0;         // 1b
    uint32_t v480m = 8;                // 5b
    uint32_t v480m_sw = 2;             // 2b
    uint32_t multi_vref_inchip_en = 1; // 2b
    uint32_t multi_vblo_inchip_en = 1; // 2b
    uint32_t v480m_vcon_inchip_en = 1; // 2b
    uint32_t dm_lk_sw = 0;             // 1b
    uint32_t r_11 = 0;                 // 1b

    // reg12
    uint32_t en_vamp = 1;          // 1b
    uint32_t lo_out_en = 0;        // 1b
    uint32_t agc_out_en = 0;       // 1b
    uint32_t agc_vb_inchip_en = 1; // 1b
    uint32_t en_rssi = 0;          // 1b
    uint32_t afcvb_offchip_en = 0; // 1b
    uint32_t afc_vo_s = 2;         // 3b
    uint32_t afcdiv = 32;          // 6b
    uint32_t spi_or_afc_480 = 0;   // 1b
    uint32_t afc_analog_en = 0;    // 1b
    uint32_t bg2_ifamp1 = 3;       // 4b
    uint32_t bg1_ifamp1 = 0;       // 4b
    uint32_t bg2_ifamp1_en = 0;    // 1b
    uint32_t bg1_ifamp1_en = 1;    // 1b

    // reg13
    uint32_t en_ifamp2_power = 0; // 2b
    uint32_t enp_ifamp2 = 1;      // 1b
    uint32_t en_ifamp1_power = 0; // 1b
    uint32_t enp_ifamp1 = 1;      // 1b
    uint32_t lna_bypass_en = 0;   // 1b
    uint32_t r_13 = 0;            // 21b

    uint32_t vco_div_real;
    if (lo_freq_khz >= 2800000) {
        vco_div = 1;
        vco_div_real = 1;
    } else if (lo_freq_khz >= 1500000) {
        vco_div = 2;
        vco_div_real = 2;
    } else if (lo_freq_khz >= 750000) {
        vco_div = 3;
        vco_div_real = 4;
    } else if (lo_freq_khz >= 375000) {
        vco_div = 4;
        vco_div_real = 8;
    } else if (lo_freq_khz >= 187500) {
        vco_div = 5;
        vco_div_real = 16;
    } else if (lo_freq_khz >= 93750) {
        vco_div = 6;
        vco_div_real = 32;
    } else {
        vco_div = 7;
        vco_div_real = 64;
    }

    uint32_t lo_freq_vco_mhz = (lo_freq_khz / 1000) * vco_div_real;

    uint32_t total_mult = lo_freq_khz * vco_div_real;
    int_data_reg0 = total_mult / 38400;
    uint32_t rem = total_mult % 38400;
    frac_data_reg1 = (rem * mode) / 38400;

    if (lo_freq_vco_mhz >= 5300) {
        vco_sel = 6;
    } else if (lo_freq_vco_mhz >= 4500) {
        vco_sel = 5;
    } else if (lo_freq_vco_mhz >= 3600) {
        vco_sel = 3;
    } else {
        vco_sel = 1;
    }

    uint32_t reg0 = ((pfd_dly_int & 0x3) << 25) | ((idn_offset_en & 0x1) << 24) | ((iup_offset_en & 0x1) << 23) | ((cp_sw_500 & 0xF) << 19) | ((cp_sw_ioff & 0x1F) << 14) | ((spi_or_afc & 0x1) << 13) | ((en_cp & 0x1) << 12) | ((fsk_sw & 0x1) << 11) | (int_data_reg0 & 0x7FF);
    uint32_t reg1 = ((conrt3b & 0x7) << 24) | (frac_data_reg1 & 0xFFFFFF);
    uint32_t reg8 = ((pfd_in_int & 0x3) << 25) | (mode & 0x1FFFFFF);
    uint32_t reg9 = ((muxout & 0x7) << 21) | ((lk_sw & 0x1) << 20) | ((lfsr_sel & 0x3) << 18) | ((sw_rfdiv_en & 0x3) << 16) | ((rfdiv45_cap_sw & 0x1) << 15) | ((sw_rfdiv_buffin & 0x3) << 13) | ((f2div_sw & 0x1) << 12) | ((i_offset & 0xF) << 8) | (fref_div & 0xFF);
    uint32_t reg10 = ((rfdiv_inamp_en & 0x1) << 23) | ((sw_vco_buffin & 0x3) << 21) | ((vcobuff_inamp_en & 0x1) << 20) | ((vco_vcon_inchip_en & 0x1) << 19) | ((afc_vcon_inchip_en0 & 0x1) << 18) | ((afc_vcon_inchip_en1 & 0x1) << 17) | ((afc_vcon_inchip_en2 & 0x1) << 16) | ((en_buff_power & 0x3) << 14) | ((vco_div & 0x7) << 11) | ((spi_vco & 0x3F) << 5) | ((vco_sel & 0x7) << 2) | (vco_currt & 0x3);
    uint32_t reg11 = ((r_11 & 0x1) << 26) | ((dm_lk_sw & 0x1) << 25) | ((v480m_vcon_inchip_en & 0x3) << 23) | ((multi_vblo_inchip_en & 0x3) << 21) | ((multi_vref_inchip_en & 0x3) << 19) | ((v480m_sw & 0x3) << 17) | ((v480m & 0x1F) << 12) | ((vtune_out_en & 0x1) << 11) | ((v480m_out_en & 0x1) << 10) | ((v480m_div1_en & 0x1) << 9) | ((lpf_r1 & 0x7) << 6) | ((lpf_c1 & 0x7) << 3) | (lpf_c2 & 0x7);
    uint32_t reg12 = ((bg1_ifamp1_en & 0x1) << 26) | ((bg2_ifamp1_en & 0x1) << 25) | ((bg1_ifamp1 & 0xF) << 21) | ((bg2_ifamp1 & 0xF) << 17) | ((afc_analog_en & 0x1) << 16) | ((spi_or_afc_480 & 0x1) << 15) | ((afcdiv & 0x3F) << 9) | ((afc_vo_s & 0x7) << 6) | ((afcvb_offchip_en & 0x1) << 5) | ((en_rssi & 0x1) << 4) | ((agc_vb_inchip_en & 0x1) << 3) | ((agc_out_en & 0x1) << 2) | ((lo_out_en & 0x1) << 1) | (en_vamp & 0x1);
    uint32_t reg13 = ((r_13 & 0x1FFFFF) << 6) | ((lna_bypass_en & 0x1) << 5) | ((enp_ifamp1 & 0x1) << 4) | ((en_ifamp1_power & 0x1) << 3) | ((enp_ifamp2 & 0x1) << 2) | ((en_ifamp2_power & 0x1) << 1);

    MM_Write2(13, reg13);
    MM_Write2(12, reg12);
    MM_Write2(11, reg11);
    MM_Write2(10, reg10);
    MM_Write2(9, reg9);
    MM_Write2(8, reg8);
    MM_Write2(1, reg1);
    MM_Write2(0, reg0);

    LOGI("Set_DM5808: %d", (uint16_t)ch);
}

static void set_channel_wrapper(int ch) {
    if (rtc6715.hw_ver == 0) {
        rtc6715_set_ch(ch);
    } else if (rtc6715.hw_ver == 1) {
        dm5808_set_ch(ch);
    }
}

int rtc6715_get_rssi() {
    static int rssi_adc = 0;
    int value = gpdac0_get();

    if (value < 0)
        return rssi_adc;

    rssi_adc = 3300 * value / 4096;
    // LOGI("rssi voltage: %02f", (float)rssi_adc / 1000);
    return rssi_adc;
}
#else
static void rtc6715_init(bool power_on, bool audio_on) {
}
static void rtc6715_check_hw_ver() {
}
static void set_channel_wrapper(int ch) {
}
#endif

void *thread_rtc6715_rssi(void *ptr) {
    for (;;) {
#if defined(HDZBOXPRO) || defined(HDZGOGGLE2)
        if (g_app_state == APP_STATE_VIDEO && g_source_info.source == SOURCE_AV_MODULE && g_setting.source.analog_module == SETTING_SOURCES_ANALOG_MODULE_INTERNAL) {
            rtc6715.rssi = rtc6715_get_rssi();
        }
#endif
        usleep(100 * 1000);
    }
}

rtc6715_t rtc6715 = {
    .init = rtc6715_init,
    .set_ch = set_channel_wrapper,
    .check_hw_ver = rtc6715_check_hw_ver,
    .rssi = 0,
    .hw_ver = 0,
};
