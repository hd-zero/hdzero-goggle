#include "battery.h"

#include "core/settings.h"
#include "driver/mcp3021.h"
#include "ui/page_common.h"
#include <stdio.h>

sys_battery_t g_battery;

// The goggles do not run outside of this range, so such a reading is wrong
#define VOLTAGE_MIN 4000 // mV
#define VOLTAGE_MAX 30000

// A bit above 4.2 V, as a full battery often reads slightly more. Counting a cell too many
// makes a full battery look empty.
#define CELL_FULL 4250 // mV

static bool cells_detected = false;

static bool is_valid(int voltage) {
    return voltage >= VOLTAGE_MIN && voltage <= VOLTAGE_MAX;
}

static int count_cells(int voltage) {
    const int count = (voltage + CELL_FULL - 1) / CELL_FULL;
    return count < CELL_MIN_COUNT ? CELL_MIN_COUNT : count > CELL_MAX_COUNT ? CELL_MAX_COUNT
                                                                            : count;
}

// The middle one of three, so that a single wrong reading has no effect
static int read_voltage_checked(void) {
    const int a = read_voltage();
    const int b = read_voltage();
    const int c = read_voltage();
    const int low = a < b ? a : b;
    const int high = a < b ? b : a;
    return c < low ? low : c > high ? high
                                    : c;
}

static void battery_detect_type(int voltage) {
    cells_detected = is_valid(voltage);
    if (cells_detected) {
        g_setting.power.cell_count = count_cells(voltage);
    }
    // Otherwise use the count of the last time until there is a valid reading
    g_battery.type = g_setting.power.cell_count;
}

void battery_init() {
    switch (g_setting.power.cell_count_mode) {
    default:
    case SETTING_POWER_CELL_COUNT_MODE_AUTO:
        battery_detect_type(read_voltage_checked());
        break;
    case SETTING_POWER_CELL_COUNT_MODE_MANUAL:
        g_battery.type = g_setting.power.cell_count;
        break;
    }
    battery_update(); // the menu needs the voltage from the start
}

void battery_update() {
    const int voltage = read_voltage();
    if (!is_valid(voltage)) {
        return;
    }
    g_battery.voltage = voltage;
    if (!cells_detected && g_setting.power.cell_count_mode == SETTING_POWER_CELL_COUNT_MODE_AUTO) {
        battery_detect_type(read_voltage_checked());
    }
}

bool battery_is_low() {
    if (g_battery.voltage == 0) {
        return false; // no valid reading yet
    }
    if (g_battery.type == 0) {
        return true;
    }
    int cell_volt = battery_get_millivolts(true);
    return cell_volt <= g_setting.power.voltage;
}

int battery_get_millivolts(bool per_cell) {
    if (per_cell && g_battery.type > 0) {
        return (g_battery.voltage + g_battery.offset) / g_battery.type;
    }
    return g_battery.voltage + g_battery.offset;
}

void battery_get_voltage_str(char *buf) {
    switch (g_setting.power.osd_display_mode) {

    default:
    case SETTING_POWER_OSD_DISPLAY_MODE_TOTAL: {
        int bat_mv = battery_get_millivolts(false);
        sprintf(buf, "%dS %d.%02dV",
                g_battery.type,
                bat_mv / 1000,
                bat_mv % 1000 / 10);
        break;
    }

    case SETTING_POWER_OSD_DISPLAY_MODE_CELL: {
        int bat_mv = battery_get_millivolts(true);
        sprintf(buf, "%dS %d.%02dV/C",
                g_battery.type,
                bat_mv / 1000,
                bat_mv % 1000 / 10);
        break;
    }
    }
}
