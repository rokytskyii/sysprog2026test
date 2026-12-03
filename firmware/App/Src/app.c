#include "app.h"
#include "mpu6050.h"
#include "bmp180.h"
#include "w25q64.h"
#include "servo.h"
#include "ov7670.h"
#include "perf.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <math.h>
#include <limits.h>

#ifndef FW_GIT_HASH
#define FW_GIT_HASH "unknown"
#endif

#define IMU_PERIOD_MS 10u
#define IMU_PERIOD_US (IMU_PERIOD_MS * 1000u)
#define BARO_PERIOD_MS 1000u
#define LED_IDLE_PERIOD_MS 500u
#define LED_INCIDENT_PERIOD_MS 50u
#define BTN_DEBOUNCE_MS 40u

#define IMPACT_THRESHOLD_G 2.5f
#define TILT_THRESHOLD_DEG 60.0f
#define COMPLEMENTARY_ALPHA 0.98f

#define FLASH_TEST_ADDR 0x00000000u /* нижній сектор; 0x00700000 часто під BP */
#define JOURNAL_BASE_ADDR 0x00100000u
#define JOURNAL_SLOT_SIZE 0x6000u /* 24 KB = 6×4K sectors */
#define JOURNAL_SLOT_COUNT 8u
#define JOURNAL_MAGIC 0xB10CB001u

#define CLI_LINE_MAX 64u

#define FLAG_BTN (1u << 0)
#define FLAG_CAM (1u << 1)
#define FLAG_JRN (1u << 2)

typedef enum
{
    MODE_CARGO = 0,
    MODE_SITE = 1
} app_mode_t;

typedef enum
{
    SYS_IDLE = 0,
    SYS_ARMED = 1,
    SYS_INCIDENT = 2
} app_sys_state_t;

typedef enum
{
    TRIG_NONE = 0,
    TRIG_BUTTON = 1,
    TRIG_IMPACT = 2,
    TRIG_TILT = 3
} trigger_reason_t;

typedef enum
{
    JRN_IDLE = 0,
    JRN_ERASE,
    JRN_WAIT_ERASE,
    JRN_WRITE_HDR,
    JRN_WRITE_FRAME,
    JRN_DONE
} journal_fsm_t;

typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint32_t seq;
    uint32_t tick_ms;
    uint8_t mode;
    uint8_t reason;
    uint8_t reserved[2];
    float ax, ay, az;
    float pitch_deg, roll_deg;
    int16_t temp_x10;
    int32_t pressure_pa;
    uint16_t frame_w;
    uint16_t frame_h;
    uint16_t frame_bytes;
    uint16_t crc;
} journal_hdr_t;

static mpu6050_t s_mpu;
static bmp180_t s_bmp;
static w25q64_t s_flash;
static servo_t s_servo;
static ov7670_t s_camera;

static const board_io_interface_t *s_board = NULL;
static const uart_rx_interface_t *s_cli = NULL;

static app_mode_t s_mode = MODE_CARGO;
static app_sys_state_t s_sys = SYS_IDLE;
static bool s_mpu_ok = false;
static bool s_bmp_ok = false;
static bool s_flash_ok = false;
static bool s_cam_ok = false;

static uint32_t s_last_imu_ms = 0;
static uint32_t s_last_baro_ms = 0;
static uint32_t s_last_led_ms = 0;
static uint32_t s_btn_t_event_cyc = 0;

static perf_stat_t s_st_imu = {.name = "imu"};
static perf_stat_t s_st_baro = {.name = "baro"};
static perf_stat_t s_st_cam = {.name = "camera"};
static perf_stat_t s_st_jrn = {.name = "journal"};
static perf_stat_t s_st_loop = {.name = "loop"};
static perf_stat_t s_st_btn_lat = {.name = "btn_latency"};

static uint32_t s_imu_t_prev_cyc = 0;
static int32_t s_imu_jitter_min_us = INT32_MAX;
static int32_t s_imu_jitter_max_us = INT32_MIN;
static uint32_t s_imu_missed = 0;

static float s_pitch = 0.0f;
static float s_roll = 0.0f;
static bool s_attitude_init = false;
static mpu6050_motion_t s_motion;
static int16_t s_temp_x10 = 0;
static int32_t s_pressure_pa = 0;

static uint8_t s_frame[OV7670_FRAME_BYTES];
static bool s_frame_valid = false;
static bool s_capture_pending = false;

static journal_fsm_t s_jrn = JRN_IDLE;
static journal_hdr_t s_jrn_hdr;
static uint32_t s_jrn_slot = 0;
static uint32_t s_jrn_seq = 0;
static uint32_t s_jrn_erase_idx = 0;
static uint32_t s_jrn_frame_off = 0;
static uint32_t s_jrn_slot_addr = 0;

static char s_cli_line[CLI_LINE_MAX];
static uint8_t s_cli_len = 0;

static osMutexId_t s_i2c_mtx = NULL;
static osMutexId_t s_spi_mtx = NULL;
static osMutexId_t s_state_mtx = NULL;

static osThreadId_t s_tid_btn = NULL;
static osThreadId_t s_tid_imu = NULL;
static osThreadId_t s_tid_cli = NULL;
static osThreadId_t s_tid_baro = NULL;
static osThreadId_t s_tid_led = NULL;
static osThreadId_t s_tid_cam = NULL;
static osThreadId_t s_tid_jrn = NULL;

static volatile bool s_reset_pending = false;

static void i2c_lock(void)
{
    if (s_i2c_mtx)
        (void)osMutexAcquire(s_i2c_mtx, osWaitForever);
}

static void i2c_unlock(void)
{
    if (s_i2c_mtx)
        (void)osMutexRelease(s_i2c_mtx);
}

static void spi_lock(void)
{
    if (s_spi_mtx)
        (void)osMutexAcquire(s_spi_mtx, osWaitForever);
}

static void spi_unlock(void)
{
    if (s_spi_mtx)
        (void)osMutexRelease(s_spi_mtx);
}

static void state_lock(void)
{
    if (s_state_mtx)
        (void)osMutexAcquire(s_state_mtx, osWaitForever);
}

static void state_unlock(void)
{
    if (s_state_mtx)
        (void)osMutexRelease(s_state_mtx);
}

static uint32_t app_now_ms(void)
{
    return (uint32_t)osKernelGetTickCount();
}

static void notify_camera(void)
{
    if (s_tid_cam)
        (void)osThreadFlagsSet(s_tid_cam, FLAG_CAM);
}

static void notify_journal(void)
{
    if (s_tid_jrn)
        (void)osThreadFlagsSet(s_tid_jrn, FLAG_JRN);
}

static uint16_t crc16_ccitt(const uint8_t *data, uint32_t len)
{
    uint16_t crc = 0xFFFFu;
    for (uint32_t i = 0; i < len; i++)
    {
        crc ^= (uint16_t)data[i] << 8;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u) : (uint16_t)(crc << 1);
    }
    return crc;
}

/** CRC лише по байтах до поля crc (через memcpy — без aliasing/FPU сюрпризів) */
static uint16_t journal_hdr_crc(const journal_hdr_t *hdr)
{
    uint8_t buf[64];
    const uint32_t n = (uint32_t)offsetof(journal_hdr_t, crc);
    if (n > sizeof(buf))
        return 0;
    memcpy(buf, hdr, n);
    return crc16_ccitt(buf, n);
}

static const char *mode_str(app_mode_t m)
{
    return (m == MODE_SITE) ? "site" : "cargo";
}

static const char *sys_str(app_sys_state_t s)
{
    switch (s)
    {
    case SYS_ARMED:
        return "ARMED";
    case SYS_INCIDENT:
        return "INCIDENT";
    default:
        return "IDLE";
    }
}

static const char *trig_str(trigger_reason_t r)
{
    switch (r)
    {
    case TRIG_BUTTON:
        return "button";
    case TRIG_IMPACT:
        return "impact";
    case TRIG_TILT:
        return "tilt";
    default:
        return "none";
    }
}

static void enter_armed(void)
{
    state_lock();
    s_sys = SYS_ARMED;
    state_unlock();
    servo_set_position(&s_servo, SERVO_ANGLE_180);
    if (s_board)
        s_board->led_write(true);
    printf("[SYS] Armed — servo locked (180 deg)\r\n");
}

static void enter_idle(void)
{
    state_lock();
    s_sys = SYS_IDLE;
    state_unlock();
    servo_set_position(&s_servo, SERVO_ANGLE_0);
    if (s_board)
        s_board->led_write(false);
    printf("[SYS] Idle — servo unlocked\r\n");
}

static void start_journal_write(uint32_t tick_ms, trigger_reason_t reason)
{
    memset(&s_jrn_hdr, 0, sizeof(s_jrn_hdr));
    s_jrn_hdr.magic = JOURNAL_MAGIC;
    s_jrn_hdr.seq = ++s_jrn_seq;
    s_jrn_hdr.tick_ms = tick_ms;
    s_jrn_hdr.mode = (uint8_t)s_mode;
    s_jrn_hdr.reason = (uint8_t)reason;
    s_jrn_hdr.ax = s_motion.accel.ax;
    s_jrn_hdr.ay = s_motion.accel.ay;
    s_jrn_hdr.az = s_motion.accel.az;
    s_jrn_hdr.pitch_deg = s_pitch;
    s_jrn_hdr.roll_deg = s_roll;
    s_jrn_hdr.temp_x10 = s_temp_x10;
    s_jrn_hdr.pressure_pa = s_pressure_pa;
    s_jrn_hdr.frame_w = OV7670_QQVGA_W;
    s_jrn_hdr.frame_h = OV7670_QQVGA_H;
    s_jrn_hdr.frame_bytes = s_frame_valid ? (uint16_t)OV7670_FRAME_BYTES : 0u;
    s_jrn_hdr.crc = journal_hdr_crc(&s_jrn_hdr);

    s_jrn_slot = (s_jrn_seq - 1u) % JOURNAL_SLOT_COUNT;
    s_jrn_slot_addr = JOURNAL_BASE_ADDR + s_jrn_slot * JOURNAL_SLOT_SIZE;
    s_jrn_erase_idx = 0;
    s_jrn_frame_off = 0;
    s_jrn = JRN_ERASE;
}

/* pending reason між raise і journal start */
static trigger_reason_t s_pending_trig = TRIG_NONE;
static uint32_t s_pending_trig_tick = 0;

static void raise_incident(uint32_t tick_ms, trigger_reason_t reason)
{
    state_lock();
    if (s_sys == SYS_INCIDENT && s_jrn != JRN_IDLE && s_jrn != JRN_DONE)
    {
        state_unlock();
        return;
    }

    if (reason == TRIG_BUTTON && s_btn_t_event_cyc != 0u)
    {
        perf_stat_add(&s_st_btn_lat, perf_now() - s_btn_t_event_cyc);
        s_btn_t_event_cyc = 0;
    }

    s_sys = SYS_INCIDENT;
    servo_set_position(&s_servo, SERVO_ANGLE_180);
    s_capture_pending = s_cam_ok;
    s_pending_trig = reason;
    s_pending_trig_tick = tick_ms;

    bool need_cam = s_capture_pending;
    bool start_jrn_now = !s_cam_ok;
    if (start_jrn_now)
    {
        s_frame_valid = false;
        start_journal_write(tick_ms, reason);
        s_pending_trig = TRIG_NONE;
    }
    state_unlock();

    perf_evt("incident");
    printf("[ALARM] Incident trigger=%s |a|=%.2fg pitch=%.1f roll=%.1f\r\n",
           trig_str(reason),
           (double)s_motion.accel.a_total,
           (double)s_pitch,
           (double)s_roll);

    if (need_cam)
        notify_camera();
    else if (start_jrn_now)
        notify_journal();
}

static void task_imu_once(uint32_t now)
{
    if (!s_mpu_ok)
        return;

    uint32_t t0 = perf_now();
    const float dt = (s_last_imu_ms == 0) ? 0.01f : (float)(now - s_last_imu_ms) * 0.001f;
    s_last_imu_ms = now;

    if (s_imu_t_prev_cyc != 0u)
    {
        int32_t dt_us = (int32_t)perf_cycles_to_us(t0 - s_imu_t_prev_cyc);
        int32_t jitter = dt_us - (int32_t)IMU_PERIOD_US;
        if (jitter < s_imu_jitter_min_us)
            s_imu_jitter_min_us = jitter;
        if (jitter > s_imu_jitter_max_us)
            s_imu_jitter_max_us = jitter;
        if (dt_us > (int32_t)(2u * IMU_PERIOD_US))
            s_imu_missed++;
    }
    s_imu_t_prev_cyc = t0;

    i2c_lock();
    bool ok = mpu6050_read_motion(&s_mpu, &s_motion);
    i2c_unlock();
    if (!ok)
    {
        uint32_t cyc = perf_now() - t0;
        perf_stat_add(&s_st_imu, cyc);
        perf_load_add_busy(cyc);
        return;
    }

    float accel_pitch = atan2f(s_motion.accel.ay, s_motion.accel.az) * (180.0f / 3.14159265f);
    float accel_roll = atan2f(-s_motion.accel.ax, s_motion.accel.az) * (180.0f / 3.14159265f);

    if (!s_attitude_init)
    {
        s_pitch = accel_pitch;
        s_roll = accel_roll;
        s_attitude_init = true;
    }
    else
    {
        s_pitch = COMPLEMENTARY_ALPHA * (s_pitch + s_motion.gyro.gx * dt) +
                  (1.0f - COMPLEMENTARY_ALPHA) * accel_pitch;
        s_roll = COMPLEMENTARY_ALPHA * (s_roll + s_motion.gyro.gy * dt) +
                 (1.0f - COMPLEMENTARY_ALPHA) * accel_roll;
    }

    state_lock();
    app_sys_state_t sys = s_sys;
    state_unlock();

    if (sys == SYS_ARMED || sys == SYS_IDLE)
    {
        if (s_motion.accel.a_total > IMPACT_THRESHOLD_G)
            raise_incident(now, TRIG_IMPACT);
        else if (fabsf(s_pitch) > TILT_THRESHOLD_DEG || fabsf(s_roll) > TILT_THRESHOLD_DEG)
            raise_incident(now, TRIG_TILT);
    }

    {
        uint32_t cyc = perf_now() - t0;
        perf_stat_add(&s_st_imu, cyc);
        perf_load_add_busy(cyc);
    }
}

static void task_baro_once(uint32_t now)
{
    if (!s_bmp_ok)
        return;
    s_last_baro_ms = now;

    uint32_t t0 = perf_now();
    i2c_lock();
    (void)bmp180_read_temperature(&s_bmp, &s_temp_x10);
    (void)bmp180_read_pressure(&s_bmp, &s_pressure_pa);
    i2c_unlock();
    {
        uint32_t cyc = perf_now() - t0;
        perf_stat_add(&s_st_baro, cyc);
        perf_load_add_busy(cyc);
    }
}

static void task_camera_once(void)
{
    state_lock();
    bool pending = s_capture_pending && s_cam_ok;
    if (pending)
        s_capture_pending = false;
    state_unlock();
    if (!pending)
        return;

    perf_evt("capture_start");
    printf("[CAM] Capture start (QQVGA gray)...\r\n");
    uint32_t t0 = perf_now();
    bool ok = ov7670_capture_gray(&s_camera, s_frame, 1500);
    {
        uint32_t cyc = perf_now() - t0;
        perf_stat_add(&s_st_cam, cyc);
        perf_load_add_busy(cyc);
    }
    state_lock();
    s_frame_valid = ok;
    trigger_reason_t trig = s_pending_trig;
    uint32_t trig_tick = s_pending_trig_tick;
    if (trig != TRIG_NONE)
    {
        start_journal_write(trig_tick, trig);
        s_pending_trig = TRIG_NONE;
    }
    state_unlock();

    perf_evt(ok ? "capture_done" : "capture_fail");
    printf("[CAM] Capture %s\r\n", ok ? "OK" : "FAIL/TIMEOUT");
    if (trig != TRIG_NONE)
        notify_journal();
}

static void task_journal_step(void)
{
    if (!s_flash_ok)
        return;

    state_lock();
    journal_fsm_t st = s_jrn;
    state_unlock();
    if (st == JRN_IDLE)
        return;

    uint32_t t0 = perf_now();
    bool did_work = false;

    spi_lock();
    state_lock();
    switch (s_jrn)
    {
    case JRN_ERASE:
        if (s_jrn_erase_idx == 0u)
            perf_evt("flash_write_start");
        if (s_jrn_erase_idx >= (JOURNAL_SLOT_SIZE / 4096u))
        {
            s_jrn = JRN_WRITE_HDR;
            break;
        }
        if (!w25q64_erase_sector_4k_start(&s_flash, s_jrn_slot_addr + s_jrn_erase_idx * 4096u))
        {
            printf("[FLASH] Erase start failed\r\n");
            s_jrn = JRN_IDLE;
            break;
        }
        did_work = true;
        s_jrn = JRN_WAIT_ERASE;
        break;

    case JRN_WAIT_ERASE:
        if (!w25q64_is_busy(&s_flash))
        {
            s_jrn_erase_idx++;
            s_jrn = JRN_ERASE;
        }
        break;

    case JRN_WRITE_HDR:
    {
        uint8_t page[256];
        memset(page, 0xFF, sizeof(page));
        memcpy(page, &s_jrn_hdr, sizeof(s_jrn_hdr));
        if (!w25q64_page_program(&s_flash, s_jrn_slot_addr, page, 256))
        {
            printf("[FLASH] Header write failed\r\n");
            s_jrn = JRN_IDLE;
            break;
        }
        did_work = true;
        {
            journal_hdr_t check;
            memset(&check, 0, sizeof(check));
            if (!w25q64_read_data(&s_flash, s_jrn_slot_addr, (uint8_t *)&check, sizeof(check)) ||
                check.magic != JOURNAL_MAGIC || check.seq != s_jrn_hdr.seq)
            {
                uint8_t sr1 = 0;
                (void)w25q64_read_status1(&s_flash, &sr1);
                printf("[FLASH] Header verify FAIL magic=0x%08lX seq=%lu SR1=0x%02X\r\n",
                       (unsigned long)check.magic,
                       (unsigned long)check.seq,
                       (unsigned)sr1);
                s_jrn = JRN_IDLE;
                break;
            }
        }
        s_jrn_frame_off = 0;
        s_jrn = (s_jrn_hdr.frame_bytes > 0) ? JRN_WRITE_FRAME : JRN_DONE;
        break;
    }

    case JRN_WRITE_FRAME:
    {
        uint32_t remain = s_jrn_hdr.frame_bytes - s_jrn_frame_off;
        uint16_t chunk = (remain > 256u) ? 256u : (uint16_t)remain;
        uint32_t addr = s_jrn_slot_addr + 256u + s_jrn_frame_off;
        if (!w25q64_page_program(&s_flash, addr, &s_frame[s_jrn_frame_off], chunk))
        {
            printf("[FLASH] Frame page write failed @%lu\r\n", (unsigned long)addr);
            s_jrn = JRN_IDLE;
            break;
        }
        did_work = true;
        s_jrn_frame_off += chunk;
        if (s_jrn_frame_off >= s_jrn_hdr.frame_bytes)
            s_jrn = JRN_DONE;
        break;
    }

    case JRN_DONE:
        perf_evt("flash_write_done");
        printf("[FLASH] Journal slot %lu seq=%lu saved (frame=%u B)\r\n",
               (unsigned long)s_jrn_slot,
               (unsigned long)s_jrn_hdr.seq,
               (unsigned)s_jrn_hdr.frame_bytes);
        s_jrn = JRN_IDLE;
        did_work = true;
        if (s_reset_pending)
        {
            s_reset_pending = false;
            s_sys = SYS_IDLE;
            servo_set_position(&s_servo, SERVO_ANGLE_0);
            s_capture_pending = false;
            s_pending_trig = TRIG_NONE;
            printf("[OK] faults cleared (deferred)\r\n");
        }
        break;

    case JRN_IDLE:
    default:
        break;
    }
    state_unlock();
    spi_unlock();

    if (did_work)
    {
        uint32_t cyc = perf_now() - t0;
        perf_stat_add(&s_st_jrn, cyc);
        perf_load_add_busy(cyc);
    }
}

static void task_led_once(uint32_t now)
{
    if (!s_board)
        return;

    state_lock();
    app_sys_state_t sys = s_sys;
    state_unlock();

    uint32_t period = LED_IDLE_PERIOD_MS;
    if (sys == SYS_ARMED)
    {
        s_board->led_write(true);
        return;
    }
    if (sys == SYS_INCIDENT)
        period = LED_INCIDENT_PERIOD_MS;

    if ((now - s_last_led_ms) >= period)
    {
        s_last_led_ms = now;
        s_board->led_toggle();
    }
}

static void cli_print_help(void)
{
    printf("Commands:\r\n");
    printf("  help              - this help\r\n");
    printf("  status            - system status\r\n");
    printf("  mode cargo|site   - select mode\r\n");
    printf("  arm | disarm      - lock/unlock servo\r\n");
    printf("  dump log          - dump journal headers\r\n");
    printf("  dump frame N      - dump slot N grayscale frame (hex) to PC\r\n");
    printf("  STATS             - DWT task stats (min/avg/max)\r\n");
    printf("  MEM               - stack usage (painting)\r\n");
    printf("  reset             - clear incident -> idle\r\n");
    printf("  sim incident      - software incident trigger\r\n");
}

static void cli_print_stats(void)
{
    perf_stat_print(&s_st_imu);
    perf_stat_print(&s_st_baro);
    perf_stat_print(&s_st_cam);
    perf_stat_print(&s_st_jrn);
    perf_stat_print(&s_st_loop);
    perf_stat_print(&s_st_btn_lat);
    printf("IMU_JITTER min_us=%ld max_us=%ld missed=%lu\r\n",
           (long)((s_imu_jitter_min_us == INT32_MAX) ? 0 : s_imu_jitter_min_us),
           (long)((s_imu_jitter_max_us == INT32_MIN) ? 0 : s_imu_jitter_max_us),
           (unsigned long)s_imu_missed);
}

static void stats_reset_all(void)
{
    perf_stat_reset(&s_st_imu);
    perf_stat_reset(&s_st_baro);
    perf_stat_reset(&s_st_cam);
    perf_stat_reset(&s_st_jrn);
    perf_stat_reset(&s_st_loop);
    perf_stat_reset(&s_st_btn_lat);
    s_imu_t_prev_cyc = 0;
    s_imu_jitter_min_us = INT32_MAX;
    s_imu_jitter_max_us = INT32_MIN;
    s_imu_missed = 0;
}

static bool journal_read_hdr(uint32_t slot, journal_hdr_t *hdr, uint16_t *crc_ok)
{
    uint32_t addr = JOURNAL_BASE_ADDR + slot * JOURNAL_SLOT_SIZE;
    spi_lock();
    bool ok = w25q64_read_data(&s_flash, addr, (uint8_t *)hdr, sizeof(*hdr));
    spi_unlock();
    if (!ok)
        return false;
    if (hdr->magic != JOURNAL_MAGIC)
        return false;

    uint16_t stored = hdr->crc;
    uint16_t calc = journal_hdr_crc(hdr);
    if (crc_ok)
        *crc_ok = (stored == calc) ? 1u : 0u;
    return true;
}

static void cli_dump_log(void)
{
    if (!s_flash_ok)
    {
        printf("[ERR] Flash not available\r\n");
        return;
    }

    printf("=== Journal dump ===\r\n");
    for (uint32_t i = 0; i < JOURNAL_SLOT_COUNT; i++)
    {
        journal_hdr_t hdr;
        uint16_t crc_ok = 0;
        if (!journal_read_hdr(i, &hdr, &crc_ok))
            continue;

        printf("#%lu seq=%lu t=%lu reason=%u mode=%u |a|=(%.2f,%.2f,%.2f) pitch=%.1f roll=%.1f P=%ld Pa frame=%u crc=%s\r\n",
               (unsigned long)i,
               (unsigned long)hdr.seq,
               (unsigned long)hdr.tick_ms,
               (unsigned)hdr.reason,
               (unsigned)hdr.mode,
               (double)hdr.ax, (double)hdr.ay, (double)hdr.az,
               (double)hdr.pitch_deg, (double)hdr.roll_deg,
               (long)hdr.pressure_pa,
               (unsigned)hdr.frame_bytes,
               crc_ok ? "OK" : "BAD");
    }
    printf("=== end ===\r\n");
}

/**
 * Вивантаження кадру слота N у hex (для хост-скрипта tools/dump_frame.py).
 * Формат:
 *   FRAME_BEGIN slot=N w=W h=H bytes=B
 *   <рядки по 32 байти hex без пробілів>
 *   FRAME_END ok=1 payload_crc=XXXX
 */
static void cli_dump_frame(uint32_t slot)
{
    if (!s_flash_ok)
    {
        printf("[ERR] Flash not available\r\n");
        return;
    }
    if (slot >= JOURNAL_SLOT_COUNT)
    {
        printf("[ERR] slot must be 0..%u\r\n", (unsigned)(JOURNAL_SLOT_COUNT - 1u));
        return;
    }

    journal_hdr_t hdr;
    uint16_t crc_ok = 0;
    if (!journal_read_hdr(slot, &hdr, &crc_ok))
    {
        printf("[ERR] slot %lu: empty (bad magic)\r\n", (unsigned long)slot);
        return;
    }
    if (!crc_ok)
    {
        /* Старі записи могли мати CRC, порахований інакше — кадр все одно віддаємо */
        printf("[WARN] slot %lu: header CRC mismatch (stored=0x%04X calc=0x%04X) — dump anyway\r\n",
               (unsigned long)slot,
               (unsigned)hdr.crc,
               (unsigned)journal_hdr_crc(&hdr));
    }
    if (hdr.frame_bytes == 0 || hdr.frame_w == 0 || hdr.frame_h == 0)
    {
        printf("[ERR] slot %lu: no frame data (frame_bytes=%u)\r\n",
               (unsigned long)slot, (unsigned)hdr.frame_bytes);
        return;
    }

    const uint32_t frame_addr = JOURNAL_BASE_ADDR + slot * JOURNAL_SLOT_SIZE + 256u;
    printf("FRAME_BEGIN slot=%lu w=%u h=%u bytes=%u\r\n",
           (unsigned long)slot,
           (unsigned)hdr.frame_w,
           (unsigned)hdr.frame_h,
           (unsigned)hdr.frame_bytes);
    fflush(stdout);

    /* Один рядок = 32 байти -> 64 hex-символи + CRLF (не printf на кожен байт) */
    static const char hexdig[] = "0123456789ABCDEF";
    uint8_t page[256];
    char line[64 + 2 + 1];
    uint16_t payload_crc = 0xFFFFu;
    uint32_t off = 0;

    while (off < hdr.frame_bytes)
    {
        uint16_t chunk = (uint16_t)((hdr.frame_bytes - off) > 256u ? 256u : (hdr.frame_bytes - off));
        spi_lock();
        bool rd_ok = w25q64_read_data(&s_flash, frame_addr + off, page, chunk);
        spi_unlock();
        if (!rd_ok)
        {
            printf("FRAME_END ok=0 err=read\r\n");
            return;
        }

        uint16_t i = 0;
        while (i < chunk)
        {
            uint16_t n = (uint16_t)(((chunk - i) > 32u) ? 32u : (chunk - i));
            for (uint16_t k = 0; k < n; k++)
            {
                uint8_t byte = page[i + k];
                payload_crc ^= (uint16_t)byte << 8;
                for (int b = 0; b < 8; b++)
                    payload_crc = (payload_crc & 0x8000u)
                                      ? (uint16_t)((payload_crc << 1) ^ 0x1021u)
                                      : (uint16_t)(payload_crc << 1);
                line[k * 2u] = hexdig[byte >> 4];
                line[k * 2u + 1u] = hexdig[byte & 0x0Fu];
            }
            line[n * 2u] = '\r';
            line[n * 2u + 1u] = '\n';
            line[n * 2u + 2u] = '\0';
            fputs(line, stdout);
            i = (uint16_t)(i + n);
        }
        off += chunk;
    }

    printf("FRAME_END ok=1 payload_crc=%04X\r\n", (unsigned)payload_crc);
    fflush(stdout);
}

static void cli_handle_line(uint32_t now, const char *line)
{
    if (strcmp(line, "help") == 0)
    {
        cli_print_help();
    }
    else if (strcmp(line, "status") == 0)
    {
        printf("status mode=%s sys=%s |a|=%.2fg pitch=%.1f roll=%.1f T=%d.%dC P=%ldPa cam=%d flash=%d jrn=%d\r\n",
               mode_str(s_mode), sys_str(s_sys),
               (double)s_motion.accel.a_total,
               (double)s_pitch, (double)s_roll,
               s_temp_x10 / 10, abs(s_temp_x10 % 10),
               (long)s_pressure_pa,
               s_cam_ok ? 1 : 0,
               s_flash_ok ? 1 : 0,
               (int)s_jrn);
    }
    else if (strcmp(line, "mode cargo") == 0)
    {
        s_mode = MODE_CARGO;
        printf("[OK] mode=cargo\r\n");
    }
    else if (strcmp(line, "mode site") == 0)
    {
        s_mode = MODE_SITE;
        printf("[OK] mode=site\r\n");
    }
    else if (strcmp(line, "arm") == 0)
    {
        enter_armed();
    }
    else if (strcmp(line, "disarm") == 0)
    {
        enter_idle();
    }
    else if (strcmp(line, "dump log") == 0)
    {
        cli_dump_log();
    }
    else if (strncmp(line, "dump frame ", 11) == 0)
    {
        /* Без sscanf (nano.specs інколи HardFault на scanf) */
        const char *p = line + 11;
        unsigned slot = 0;
        int digits = 0;
        while (*p >= '0' && *p <= '9')
        {
            slot = slot * 10u + (unsigned)(*p - '0');
            p++;
            digits++;
        }
        if (digits > 0)
        {
            printf("[ACK] dump frame %u\r\n", slot);
            cli_dump_frame(slot);
        }
        else
            printf("[ERR] usage: dump frame N\r\n");
    }
    else if (strcmp(line, "reset") == 0)
    {
        state_lock();
        if (s_jrn != JRN_IDLE && s_jrn != JRN_DONE)
        {
            s_reset_pending = true;
            state_unlock();
            printf("[WARN] journal busy — reset deferred until write done\r\n");
        }
        else
        {
            s_jrn = JRN_IDLE;
            s_capture_pending = false;
            s_pending_trig = TRIG_NONE;
            s_reset_pending = false;
            state_unlock();
            enter_idle();
            printf("[OK] faults cleared\r\n");
        }
    }
    else if (strcmp(line, "sim incident") == 0)
    {
        s_btn_t_event_cyc = perf_now();
        raise_incident(now, TRIG_BUTTON);
    }
    else if (strcmp(line, "STATS") == 0 || strcmp(line, "stats") == 0)
    {
        cli_print_stats();
    }
    else if (strcmp(line, "STATS clear") == 0 || strcmp(line, "stats clear") == 0)
    {
        stats_reset_all();
        printf("[OK] stats cleared\r\n");
    }
    else if (strcmp(line, "MEM") == 0 || strcmp(line, "mem") == 0)
    {
        uint32_t used = perf_stack_used_bytes();
        uint32_t reserve = perf_stack_reserve_bytes();
        printf("STACK used=%lu reserve=%lu free=%lu\r\n",
               (unsigned long)used,
               (unsigned long)reserve,
               (unsigned long)((reserve > used) ? (reserve - used) : 0u));
        /* Additive Lab4: per-task high-water (bytes free left on stack) */
        const osThreadId_t tids[] = {
            s_tid_btn, s_tid_imu, s_tid_cli, s_tid_baro, s_tid_led, s_tid_cam, s_tid_jrn};
        const char *names[] = {
            "btn", "imu", "cli", "baro", "led", "camera", "journal"};
        for (unsigned i = 0; i < sizeof(tids) / sizeof(tids[0]); i++)
        {
            if (!tids[i])
                continue;
            uint32_t free_b = osThreadGetStackSpace(tids[i]);
            printf("TASKSTACK name=%s free=%lu\r\n", names[i], (unsigned long)free_b);
        }
        printf("HEAP free=%lu\r\n", (unsigned long)xPortGetFreeHeapSize());
    }
    else if (line[0] != '\0')
    {
        printf("[ERR] Unknown: '%s' (try help)\r\n", line);
    }
}

static void task_cli_poll(uint32_t now)
{
    if (!s_cli)
        return;

    uint8_t b;
    while (s_cli->read_byte(&b))
    {
        if (b == '\r' || b == '\n')
        {
            if (s_cli_len > 0)
            {
                s_cli_line[s_cli_len] = '\0';
                cli_handle_line(now, s_cli_line);
                s_cli_len = 0;
            }
            continue;
        }
        if (s_cli_len + 1u < CLI_LINE_MAX)
            s_cli_line[s_cli_len++] = (char)b;
    }
}

/* ==================== FreeRTOS threads ==================== */

static void thr_btn(void *arg)
{
    (void)arg;
    for (;;)
    {
        (void)osThreadFlagsWait(FLAG_BTN, osFlagsWaitAny, osWaitForever);
        s_btn_t_event_cyc = perf_now();
        perf_evt("btn_press");
        osDelay(BTN_DEBOUNCE_MS);
        if (s_board && s_board->button_is_pressed())
        {
            state_lock();
            app_sys_state_t sys = s_sys;
            state_unlock();
            /* Повторний інцидент у INCIDENT ігнорується raise_incident;
             * EVT btn_press уже залоговано (доказ життя кнопки під CAM). */
            if (sys == SYS_ARMED || sys == SYS_IDLE)
                raise_incident(app_now_ms(), TRIG_BUTTON);
        }
    }
}

static void thr_imu(void *arg)
{
    (void)arg;
    uint32_t wake = app_now_ms();
    for (;;)
    {
        wake += IMU_PERIOD_MS;
        uint32_t now = app_now_ms();
        if ((int32_t)(wake - now) > 0)
            osDelay(wake - now);
        else
            wake = now;
        uint32_t t_loop = perf_now();
        task_imu_once(app_now_ms());
        perf_stat_add(&s_st_loop, perf_now() - t_loop);
        /* LOAD раз на ~1 с навіть якщо MPU fail / early return у task_imu_once */
        perf_load_poll();
    }
}

static void thr_cli(void *arg)
{
    (void)arg;
    for (;;)
    {
        task_cli_poll(app_now_ms());
        osDelay(5);
    }
}

static void thr_baro(void *arg)
{
    (void)arg;
    uint32_t wake = app_now_ms();
    for (;;)
    {
        wake += BARO_PERIOD_MS;
        uint32_t now = app_now_ms();
        if ((int32_t)(wake - now) > 0)
            osDelay(wake - now);
        else
            wake = now;
        task_baro_once(app_now_ms());
    }
}

static void thr_led(void *arg)
{
    (void)arg;
    for (;;)
    {
        task_led_once(app_now_ms());
        osDelay(10);
    }
}

static void thr_camera(void *arg)
{
    (void)arg;
    for (;;)
    {
        (void)osThreadFlagsWait(FLAG_CAM, osFlagsWaitAny, osWaitForever);
        task_camera_once();
    }
}

static void thr_journal(void *arg)
{
    (void)arg;
    for (;;)
    {
        state_lock();
        journal_fsm_t st = s_jrn;
        state_unlock();
        if (st == JRN_IDLE)
            (void)osThreadFlagsWait(FLAG_JRN, osFlagsWaitAny, 20);
        task_journal_step();
        if (s_jrn == JRN_WAIT_ERASE)
            osDelay(1);
    }
}

void app_button_exti_isr(void)
{
    if (s_tid_btn)
        (void)osThreadFlagsSet(s_tid_btn, FLAG_BTN);
}

void app_start_tasks(void)
{
    const osMutexAttr_t mtx_attr = {.name = "bus"};
    s_i2c_mtx = osMutexNew(&mtx_attr);
    s_spi_mtx = osMutexNew(&mtx_attr);
    s_state_mtx = osMutexNew(&mtx_attr);

    /* float printf / raise_incident потребують глибокий стек (~1–1.5 KiB+) */
    const osThreadAttr_t a_btn = {.name = "btn", .stack_size = 2048, .priority = osPriorityRealtime};
    const osThreadAttr_t a_imu = {.name = "imu", .stack_size = 1536, .priority = osPriorityHigh};
    const osThreadAttr_t a_cli = {.name = "cli", .stack_size = 2048, .priority = osPriorityNormal};
    const osThreadAttr_t a_baro = {.name = "baro", .stack_size = 1024, .priority = osPriorityBelowNormal};
    const osThreadAttr_t a_led = {.name = "led", .stack_size = 512, .priority = osPriorityLow};
    const osThreadAttr_t a_cam = {.name = "camera", .stack_size = 1536, .priority = osPriorityLow};
    const osThreadAttr_t a_jrn = {.name = "journal", .stack_size = 1536, .priority = osPriorityBelowNormal};

    s_tid_btn = osThreadNew(thr_btn, NULL, &a_btn);
    s_tid_imu = osThreadNew(thr_imu, NULL, &a_imu);
    s_tid_cli = osThreadNew(thr_cli, NULL, &a_cli);
    s_tid_baro = osThreadNew(thr_baro, NULL, &a_baro);
    s_tid_led = osThreadNew(thr_led, NULL, &a_led);
    s_tid_cam = osThreadNew(thr_camera, NULL, &a_cam);
    s_tid_jrn = osThreadNew(thr_journal, NULL, &a_jrn);
}

void app_init(const i2c_interface_t *i2c_bus,
              const sccb_interface_t *sccb_bus,
              const spi_interface_t *spi_bus,
              const pwm_interface_t *pwm_bus,
              const board_io_interface_t *board_io,
              const camera_parallel_interface_t *cam_parallel,
              const uart_rx_interface_t *cli_uart,
              void (*delay_ms)(uint32_t))
{
    s_board = board_io;
    s_cli = cli_uart;

    /* DWT CYCCNT + stack paint — без цього LOAD/STATS дають 0 поза дебагером */
    perf_init();
    perf_stack_paint();

    printf("\r\n=======================================================\r\n");
    printf("  Incident Recorder: Black Box (Lab 4 product)\r\n");
    printf("  FreeRTOS | QQVGA gray | git=%s\r\n", FW_GIT_HASH);
    printf("=======================================================\r\n");
    stats_reset_all();

    if (servo_init(&s_servo, pwm_bus))
    {
        servo_set_position(&s_servo, SERVO_ANGLE_0);
        printf("[OK]     Servo PWM ready\r\n");
    }

    s_mpu_ok = mpu6050_init(&s_mpu, i2c_bus, MPU6050_DEFAULT_ADDR);
    printf(s_mpu_ok ? "[OK]     MPU-6050 ±8g @100Hz\r\n" : "[WARN]   MPU-6050 init failed\r\n");

    /* Wake GY-89 companions (як у ЛР2) */
    uint8_t l3g_wake = 0x0F;
    i2c_bus->write_reg(0x6B, 0x20, &l3g_wake, 1);
    uint8_t lsm_wake = 0x57;
    i2c_bus->write_reg(0x1D, 0x20, &lsm_wake, 1);

    s_bmp_ok = bmp180_init(&s_bmp, i2c_bus, BMP180_DEFAULT_ADDR, delay_ms);
    printf(s_bmp_ok ? "[OK]     BMP180 ready\r\n" : "[WARN]   BMP180 init failed\r\n");

    uint8_t cam_pid = 0, cam_ver = 0;
    if (ov7670_init(&s_camera, sccb_bus, cam_parallel, OV7670_SCCB_ADDR, delay_ms) &&
        ov7670_read_id(&s_camera, &cam_pid, &cam_ver) && cam_pid == 0x76)
    {
        s_cam_ok = ov7670_configure_qqvga_yuv(&s_camera);
        printf(s_cam_ok ? "[OK]     OV7670 QQVGA YUV configured (PID=0x%02X)\r\n" : "[WARN]   OV7670 config failed\r\n",
               cam_pid);
    }
    else
    {
        printf("[WARN]   OV7670 not detected (PID=0x%02X VER=0x%02X)\r\n", cam_pid, cam_ver);
    }

    uint8_t mfg = 0, type = 0, cap = 0;
    if (w25q64_init(&s_flash, spi_bus) && w25q64_read_jedec_id(&s_flash, &mfg, &type, &cap))
    {
        uint8_t sr1 = 0;
        (void)w25q64_read_status1(&s_flash, &sr1);
        bool test_ok = w25q64_self_test(&s_flash, FLASH_TEST_ADDR);
        s_flash_ok = test_ok;
        printf("[%s]  W25Q64 JEDEC %02X %02X %02X SR1=0x%02X self-test=%s\r\n",
               test_ok ? "OK" : "ERROR",
               mfg, type, cap, sr1,
               test_ok ? "PASS" : "FAIL");
    }
    else
    {
        printf("[ERROR]  Flash init failed\r\n");
    }

    printf("\r\nType 'help'. Button B1 / impact / tilt -> incident.\r\n");
    printf("Default state: IDLE (1 Hz LED). Use 'arm' for Armed mode.\r\n\r\n");
}
