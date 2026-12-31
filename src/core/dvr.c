#include "dvr.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <log/log.h>
#include <minIni.h>

#include "../conf/targets.h"

#include "core/app_state.h"
#include "core/msp_displayport.h"
#include "core/settings.h"
#include "driver/hardware.h"
#include "record/record_definitions.h"
#include "record/repair_sys.h"
#include "ui/page_common.h"
#include "util/sdcard.h"
#include "util/system.h"

bool dvr_is_recording = false;
bool record_pending = false;

static time_t dvr_recording_start = 0;
static pthread_mutex_t dvr_mutex;
static bool osd_held_back = false; // the FPGA leaves the OSD out of the recorder's picture (dvr_put_repair)

static bool dvr_put_repair(int rows_sent);
static bool dvr_repair_given_up(void);

// What the record program says it does (RecordStatus_e in record/record.h), -1 if there is nothing to read.
static int dvr_record_status(void) {
    int ret = -1;
    FILE *fp = fopen("/tmp/record.dat", "r");
    if (fp) {
        if (fscanf(fp, "%d", &ret) != 1)
            ret = -1;
        fclose(fp);
    }
    return ret;
}

///////////////////////////////////////////////////////////////////
//-1=error;
// 0=idle,1=recording,2=stopped,3=No SD card,4=recorf file path error,
// 5=SD card Full,6=Encoder error,7=Open Record File Failed
void dvr_update_status() {
    pthread_mutex_lock(&dvr_mutex);
    if (dvr_is_recording) {
        if (dvr_record_status() != 1) {
            dvr_is_recording = false;
            system_script(REC_STOP);
            record_pending = false;
            sleep(2);                         // wait for record process
        }
    }
    // The record program touches no frame any more: whatever is being recorded or streamed gets its
    // OSD the usual way again.
    if (osd_held_back && dvr_repair_given_up()) {
        LOGW("breakup repair: given up by the record program");
        dvr_put_repair(0);
        sync();
    }
    pthread_mutex_unlock(&dvr_mutex);
}

void dvr_enable_line_out(bool enable) {
    char buf[128];
    if (enable) {
        snprintf(buf, sizeof(buf), "%s out_on", AUDIO_SEL_SH);
        system_exec(buf);
        snprintf(buf, sizeof(buf), "%s out_linein_on", AUDIO_SEL_SH);
        system_exec(buf);
        snprintf(buf, sizeof(buf), "%s out_dac_off", AUDIO_SEL_SH);
        system_exec(buf);
    } else {
        snprintf(buf, sizeof(buf), "%s out_off", AUDIO_SEL_SH);
        system_exec(buf);
    }
}

void dvr_select_audio_source(uint8_t source) {
    char buf[128];
    char *audio_source[3] = {
        "in_mic1",
        "in_mic2",
        "in_linein"};

    if (source > 2)
        source = 2;
    snprintf(buf, sizeof(buf), "%s %s", AUDIO_SEL_SH, audio_source[source]);
    system_exec(buf);
}

// The breakup repair works on the blocks of the picture the link sent, so it has to know how the
// goggles stretched that on the way to the recorder. Returns how many rows of pixels the link sends
// in this mode (the record program sees the rest from the picture itself, link_picture.h), or 0
// where the repair is not possible: 1080p on the BoxPro arrives scaled down, with less than was sent.
static int dvr_rows_sent(video_resolution_t fmt) {
    switch (fmt) {
    case VR_720P60:
    case VR_720P50:
    case VR_720P30:
    case VR_960x720P60:
        return 720;
    case VR_540P90:
    case VR_540P90_CROP:
    case VR_540P60:
        return 540;
#if defined(HDZGOGGLE) || defined(HDZGOGGLE2)
    case VR_1080P30:
        return 1080;
        // Not 1080p24: the VTX firmware has no such mode, so how the link would send it is not known.
#endif
    default:
        return 0;
    }
}

// Has the record program given the repair up, or crashed while it ran? It stays off then until the
// next power cycle.
static bool dvr_repair_given_up(void) {
    return access(REPAIR_OFF_FILE, F_OK) == 0;
}

// Returns whether that changed the file.
static bool dvr_put_vi_number(const char *key, int value) {
    if (ini_getl("vi", key, -1, REC_CONF) == value) // spares the flash
        return false;
    ini_putl("vi", key, value, REC_CONF);
    return true;
}

// Switch the link breakup repair of the record program on or off: record.conf, [vi]
// repair_breakup, repair_rows and repair_osd. rows_sent: see dvr_rows_sent; 0 for off. Call with dvr_mutex held: the menu and the camera-mode
// detection (HDZERO_detect) both come here, on threads of their own.
//
// While the repair is on, the picture the recorder gets from the FPGA has no OSD, whatever
// "Record OSD" says: an OSD digit that changes would look like breakup. The FPGA then lays the
// OSD over the screens only. With "Record OSD" on, the record program puts it back into the
// recording and the stream after the repair (repair_osd), from the OSD this program draws into
// /dev/fb0. "Record OSD" is read here, so a change to it takes effect when the menu is left.
// When the repair goes off, "Record OSD" applies to the FPGA again; the
// menu and HDMI in set the register their own way (Display_UI_init, Source_HDMI_in), and keep
// what they set. Returns whether record.conf has changed.
static bool dvr_put_repair(int rows_sent) {
    bool on = rows_sent != 0, changed = false;

    if (on) {
        Display_Osd(false);
        osd_held_back = true;
    } else if (osd_held_back) {
        if (g_hw_stat.source_mode == SOURCE_MODE_HDZERO || g_hw_stat.source_mode == SOURCE_MODE_AV)
            Display_Osd(g_setting.record.osd);
        osd_held_back = false;
    }
    if (on)
        changed |= dvr_put_vi_number("repair_rows", rows_sent);
    changed |= dvr_put_vi_number("repair_breakup", on ? 1 : 0);
    changed |= dvr_put_vi_number("repair_osd", on && g_setting.record.osd ? 1 : 0);
    return changed;
}

// The picture is not the HDZero receiver's (any more). dvr_update_vi_conf() says so too; this
// is for where that is not called, or was called while HDZERO_detect() could still come after it.
void dvr_repair_off(void) {
    pthread_mutex_lock(&dvr_mutex);
    bool changed = dvr_put_repair(0);
    pthread_mutex_unlock(&dvr_mutex);
    if (changed)
        sync();
}

// video input config
static void dvr_put_vi_conf(video_resolution_t fmt, int rows_sent) {
    pthread_mutex_lock(&dvr_mutex);
    if (dvr_repair_given_up())
        rows_sent = 0;
    dvr_put_repair(rows_sent);
    switch (fmt) {
    case VR_720P50:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 50, REC_CONF);
        break;
    case VR_720P60:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 60, REC_CONF);
        break;
    case VR_720P30:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 30, REC_CONF);
        break;
    case VR_540P90:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 90, REC_CONF);
        break;
    case VR_540P60:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 60, REC_CONF);
        break;
    case VR_960x720P60:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 60, REC_CONF);
        break;
    case VR_540P90_CROP:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 90, REC_CONF);
        break;
#if defined(HDZGOGGLE) || defined(HDZGOGGLE2)
    case VR_1080P30:
        ini_putl("vi", "width", 1920, REC_CONF);
        ini_putl("vi", "height", 1080, REC_CONF);
        ini_putl("vi", "fps", 30, REC_CONF);
        break;
    case VR_1080P24:
        ini_putl("vi", "width", 1920, REC_CONF);
        ini_putl("vi", "height", 1080, REC_CONF);
        ini_putl("vi", "fps", 50, REC_CONF);
        break;
    case VR_1080P50:
        ini_putl("vi", "width", 1920, REC_CONF);
        ini_putl("vi", "height", 1080, REC_CONF);
        ini_putl("vi", "fps", 50, REC_CONF);
        break;
    case VR_1080P60:
        ini_putl("vi", "width", 1920, REC_CONF);
        ini_putl("vi", "height", 1080, REC_CONF);
        ini_putl("vi", "fps", 59, REC_CONF); // If set fps to 60, DVR is wrong. I don't know why. 59 or 61 is ok.
        break;
#elif defined HDZBOXPRO
    case VR_1080P30:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 60, REC_CONF);
        break;
    case VR_1080P24:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 50, REC_CONF);
        break;
    case VR_1080P50:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 50, REC_CONF);
        break;
    case VR_1080P60:
        ini_putl("vi", "width", 1280, REC_CONF);
        ini_putl("vi", "height", 720, REC_CONF);
        ini_putl("vi", "fps", 59, REC_CONF); // If set fps to 60, DVR is wrong. I don't know why. 59 or 61 is ok.
        break;
#endif
    }
    pthread_mutex_unlock(&dvr_mutex);
    sync();

    LOGI("update_record_vi_conf: fmt=%d, repair=%d", fmt, rows_sent);
}

// For the menu, analog and HDMI pictures: they have no link blocks to repair.
void dvr_update_vi_conf(video_resolution_t fmt) {
    dvr_put_vi_conf(fmt, 0);
}

// For the HDZero receiver's picture: with the breakup repair if the user asked for it and the
// picture allows it.
void dvr_update_link_vi_conf(video_resolution_t fmt) {
    dvr_put_vi_conf(fmt, g_setting.record.repair_breakup ? dvr_rows_sent(fmt) : 0);
}

void dvr_toggle() {
    dvr_cmd(DVR_TOGGLE);
}

void dvr_star() {
    pthread_mutex_lock(&dvr_mutex);
    if (dvr_is_recording) {
        char current_dvr_file[256] = "";
        FILE *now_recording_file = fopen(NOW_RECORDING_FILE, "r");
        if (now_recording_file) {
            const size_t read_count = fread(current_dvr_file, 1, sizeof(current_dvr_file) - 1, now_recording_file);
            if (ferror(now_recording_file) == 0) {
                current_dvr_file[read_count] = '\0';
                strcat(current_dvr_file, REC_starSUFFIX);
                FILE *like_file = fopen(current_dvr_file, "a");
                if (like_file) {
                    unsigned recording_duration_s = time(NULL) - dvr_recording_start;
                    unsigned minutes = recording_duration_s / 60;
                    unsigned seconds = recording_duration_s % 60;
                    fprintf(like_file, REC_starFORMAT, minutes, seconds);
                    fclose(like_file);
                }
            }
            fclose(now_recording_file);
        }
    }
    pthread_mutex_unlock(&dvr_mutex);
}

static void dvr_update_record_conf() {
    int bitrate_scale;
    switch (g_setting.record.bitrate_scale) {
    case SETTING_RECORD_BITRATE_SCALE_NORMAL:
        bitrate_scale = 1;
        break;
    case SETTING_RECORD_BITRATE_SCALE_HALF:
        bitrate_scale = 2;
        break;
    case SETTING_RECORD_BITRATE_SCALE_QUARTER:
        bitrate_scale = 4;
        break;
    default:
        bitrate_scale = 1;
        break;
    }
    if (g_setting.record.format_ts)
        ini_puts("record", "type", "ts", REC_CONF);
    else
        ini_puts("record", "type", "mp4", REC_CONF);

    if (g_source_info.source == SOURCE_HDZERO) {
        LOGI("CAM_MODE=%d", CAM_MODE);
        if (CAM_MODE == VR_1080P30 || CAM_MODE == VR_1080P24) {
            ini_putl("venc", "width", 1920, REC_CONF);
            ini_putl("venc", "height", 1080, REC_CONF);
        } else {
            ini_putl("venc", "width", 1280, REC_CONF);
            ini_putl("venc", "height", 720, REC_CONF);
        }

        if (CAM_MODE == VR_1080P30) { // 1080p30
            ini_putl("venc", "fps", 60, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
        } else if (CAM_MODE == VR_1080P24) { // 1080p24
            ini_putl("venc", "fps", 50, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
        } else if (CAM_MODE == VR_540P90 || CAM_MODE == VR_540P90_CROP) { // 90fps
            ini_putl("venc", "fps", 90, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
        } else {
            ini_putl("venc", "fps", 60, REC_CONF);
            ini_putl("venc", "kbps", 24000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 1, REC_CONF);
        }
    } else if (g_source_info.source == SOURCE_AV_IN || g_source_info.source == SOURCE_AV_MODULE) { // Analog
        ini_putl("venc", "width", 1280, REC_CONF);
        ini_putl("venc", "height", 720, REC_CONF);

        ini_putl("venc", "kbps", 24000 / bitrate_scale, REC_CONF);
        ini_putl("venc", "h265", 1, REC_CONF);
        if (g_hw_stat.av_pal[g_hw_stat.is_av_in])
            ini_putl("venc", "fps", 50, REC_CONF);
        else
            ini_putl("venc", "fps", 60, REC_CONF);
    } else if (g_source_info.source == SOURCE_HDMI_IN) {
        LOGI("g_hw_stat.hdmiin_vtmg=%d", g_hw_stat.hdmiin_vtmg);
        switch (g_hw_stat.hdmiin_vtmg) {
        case HDMIIN_VTMG_1080P60:
            ini_putl("venc", "width", 1920, REC_CONF);
            ini_putl("venc", "height", 1080, REC_CONF);
            ini_putl("venc", "fps", 60, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
            break;
        case HDMIIN_VTMG_1080P50:
            ini_putl("venc", "width", 1920, REC_CONF);
            ini_putl("venc", "height", 1080, REC_CONF);
            ini_putl("venc", "fps", 50, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
            break;
        case HDMIIN_VTMG_1080Pother:
            ini_putl("venc", "width", 1920, REC_CONF);
            ini_putl("venc", "height", 1080, REC_CONF);
            ini_putl("venc", "fps", 50, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
            break;
        case HDMIIN_VTMG_720P50:
            ini_putl("venc", "width", 1280, REC_CONF);
            ini_putl("venc", "height", 720, REC_CONF);
            ini_putl("venc", "fps", 50, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
            break;
        case HDMIIN_VTMG_720P60:
            ini_putl("venc", "width", 1280, REC_CONF);
            ini_putl("venc", "height", 720, REC_CONF);
            ini_putl("venc", "fps", 60, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
            break;
        case HDMIIN_VTMG_720P100:
            ini_putl("venc", "width", 1280, REC_CONF);
            ini_putl("venc", "height", 720, REC_CONF);
            ini_putl("venc", "fps", 90, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
            break;
        default:
            ini_putl("venc", "width", 1280, REC_CONF);
            ini_putl("venc", "height", 720, REC_CONF);
            ini_putl("venc", "fps", 60, REC_CONF);
            ini_putl("venc", "kbps", 34000 / bitrate_scale, REC_CONF);
            ini_putl("venc", "h265", 0, REC_CONF);
            break;
        }
    }

    ini_putl("record", "audio", g_setting.record.audio, REC_CONF);
    dvr_select_audio_source(g_setting.record.audio_source);
    ini_putl("record", "naming", g_setting.record.naming, REC_CONF);

    sync();
}

void dvr_cmd(osd_dvr_cmd_t cmd) {
    LOGI("dvr_cmd: sdcard=%d, recording=%d, cmd=%d", g_sdcard_enable, dvr_is_recording, cmd);

    bool start_rec = dvr_is_recording;

    switch (cmd) {
    case DVR_TOGGLE:
        start_rec = !dvr_is_recording && !record_pending;
        break;
    case DVR_STOP:
        start_rec = false;
        break;
    case DVR_START:
        start_rec = true;
        break;
    }

    if (!g_sdcard_enable) {
        record_pending = start_rec;
        return;
    }

    pthread_mutex_lock(&dvr_mutex);

    if (start_rec) {
        if (!dvr_is_recording && !sdcard_is_full()) {
            dvr_update_record_conf();
            if (g_sdcard_ready) {
                dvr_is_recording = true;
                record_pending = false;
                usleep(100 * 1000);
                system_script(REC_START);
                dvr_recording_start = time(NULL);
                sleep(2); // wait for record process
            } else {
                record_pending = true;
            }
        }
    } else {
        if (dvr_is_recording) {
            dvr_is_recording = false;
            system_script(REC_STOP);
            sleep(2); // wait for record process
        }
    }

    pthread_mutex_unlock(&dvr_mutex);
}

// Go on in a new file. All of it with dvr_mutex held, and dvr_is_recording stays true: so whoever stops the recording
// meanwhile (the record button, the menu) waits, and then does stop it.
void dvr_restart(void) {
    pthread_mutex_lock(&dvr_mutex);
    if (dvr_is_recording && g_app_state == APP_STATE_VIDEO) {
        system_script(REC_STOP);
        sleep(2); // wait for record process
        if (g_app_state == APP_STATE_VIDEO && g_sdcard_enable && g_sdcard_ready && !sdcard_is_full()) {
            dvr_update_record_conf();
            usleep(100 * 1000);
            system_script(REC_START);
            dvr_recording_start = time(NULL);
            sleep(2); // wait for record process
            // It may still be stopping the stream, which takes up to 4 s. Until it records, dvr_update_status() would
            // take that for a recording that has ended, and stop the new one. (Above 2: it cannot record.)
            for (int i = 0; i < 6; i++) {
                int status = dvr_record_status();
                if (status == 1 || status > 2)
                    break;
                sleep(1);
            }
        } else {
            dvr_is_recording = false;
        }
    }
    pthread_mutex_unlock(&dvr_mutex);
}
