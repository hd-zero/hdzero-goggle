#include "mcp3021.h"

#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <log/log.h>

#include "core/common.hh"
#include "i2c.h"

void mcp3021_init() {
    read_voltage();
}

// The number of the device depends on which chips answered when the drivers were loaded.
// Without this one, a temperature sensor gets its number.
static FILE *open_mcp3021(void) {
    char path[80], name[32];

    for (int i = 0; i < 8; i++) {
        snprintf(path, sizeof(path), "/sys/bus/iio/devices/iio:device%d/name", i);
        FILE *fp = fopen(path, "r");
        if (!fp)
            continue;
        const bool found = fgets(name, sizeof(name), fp) && strncmp(name, "mcp3021", 7) == 0;
        fclose(fp);
        if (found) {
            snprintf(path, sizeof(path), "/sys/bus/iio/devices/iio:device%d/in_voltage0_raw", i);
            return fopen(path, "r");
        }
    }
    return NULL;
}

int mcp_read_voltage() {
    char buf[128];
    FILE *fp;
    int i;

    fp = open_mcp3021();
    if (!fp) {
        static bool bFirst = true;
        if (bFirst) {
            LOGE("mcp_read_voltage: open error.");
            bFirst = false;
        }
        return -1;
    }

    if (fgets(buf, 60, fp) != NULL)
        i = atoi(buf);
    else
        i = -1;
    fclose(fp);
    return i;
}

int aduc_read_voltage() {
    int vl, vh;
    double vol;

    vl = I2C_Read(ADDR_FPGA, 0x12);
    vh = I2C_Read(ADDR_FPGA, 0x13);
    //  LOGI("ADUC: %x %x", vh,vl);

    if (getHwRevision() == HW_REV_UNKNOWN) {
        if ((vl == 0) && (vh == 0)) {
            setHwRevision(HW_REV_1);
        } else {
            setHwRevision(HW_REV_2);
        }

        LOGI("Voltage ADC is %s", getHwRevision() == HW_REV_1 ? "mcp" : "aduc");

        if (getHwRevision() == HW_REV_1) {
            return mcp_read_voltage();
        }
    }

    vl = (vh << 8) | vl;
    vol = (double)vl * 6.50 + 270;
    return (int)vol; // in mV
}

int read_voltage() {
    int vol;
    if (getHwRevision() == HW_REV_1)
        vol = mcp_read_voltage();
    else
        vol = aduc_read_voltage();
    // LOGI("Voltage = %dmV",vol);
    return vol;
}
