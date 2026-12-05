/*
 * Juvenal Face V2 - animacao natural e reacoes do assistente.
 * ESP32-S3 N16R8 / GC9A01 240x240 (SPI2) / LVGL 9.4
 * WS2812 onboard GPIO48 (RMT, nao compartilha SPI2).
 *
 * LVGL roda na sua task; RGB e publicado ao unico controlador do LED.
 * Outras tasks publicam somente um pequeno evento atomico.
 * Nenhuma operacao de display/LED entra na task I2S ou do wake word.
 */
#include <stdbool.h>
#include <stdint.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/spi_master.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_io_spi.h"
#include "esp_lcd_gc9a01.h"
#include "esp_lvgl_port.h"
#include "juvenal_led.h"
#include "juvenal_speaker.h"
#include "lvgl.h"
#include "juvenal_face_neutral.h"
#include "juvenal_config.h"

#define LCD_W                  240
#define LCD_H                  240
#define LCD_HOST               SPI2_HOST
#define LCD_CLOCK_HZ           (20 * 1000 * 1000)
#define LCD_PIN_SCLK           14
#define LCD_PIN_MOSI           13
#define LCD_PIN_DC             9
#define LCD_PIN_CS             8
#define LCD_PIN_RST            7
#define LCD_BUFFER_LINES       20
#define LED_GPIO               48
#define TICK_MS                50
#define WAKE_SURPRISE_MS       640U
#define RESULT_DISPLAY_MS      1500U
#define BROW_TOP               46
#define REACTION_DISPLAY_MS    2000U
#define TWITCH_PULSE_MS        250U
#define TWITCH_BURST_MS        (3U * TWITCH_PULSE_MS)
#define TWITCH_GROUP_MS        (TWITCH_BURST_MS + 200U)
#define TWITCH_GROUPS          5U
#define EXPRESSION_TEETH       5

_Static_assert(JUVENAL_SLEEP_TIMEOUT_SECONDS > 0 &&
               JUVENAL_SLEEP_TIMEOUT_SECONDS <= JUVENAL_FACE_SLEEP_TIMEOUT_MAX_SECONDS,
               "Invalid face sleep timeout");

#define CLR_BG         0x07151F
#define CLR_OUTLINE    0x164052
#define CLR_EYES       0x7AF4E7
#define CLR_PUPIL      0x11364A
#define CLR_SHINE      0xFFFFFF
#define CLR_MOUTH      0xD8FFF8
#define CLR_ACCENT     0x30DCD1
#define CLR_SLEEP      0x2F777B
#define CLR_SAD        0x75BDBD

static const char *TAG = "JUVENAL_FACE";

typedef enum {
    POSE_IDLE = 0,
    POSE_SLEEP,
    POSE_WAKE,
    POSE_SOUND_WAKE,
    POSE_LISTENING,
    POSE_SENDING,
    POSE_SUCCESS,
    POSE_ERROR
} face_pose_t;

static portMUX_TYPE s_event_mux = portMUX_INITIALIZER_UNLOCKED;
static int s_event;
static bool s_display_paused;
static bool s_is_sleeping;
static unsigned s_sleep_timeout_seconds = JUVENAL_SLEEP_TIMEOUT_SECONDS;
static int s_requested_expression = -1;
static bool s_requested_visual_only;
static unsigned s_expression_revision;
static bool s_expression_presented;
static unsigned s_rendered_revision;
static int s_expression = -1;  /* Somente task LVGL */
static bool s_expression_visual_only;
static uint32_t s_expression_since;

typedef enum {
    MOTION_STILL,
    MOTION_THINKING,
    MOTION_CELEBRATE,
    MOTION_LOOK_AROUND,
    MOTION_EYE_TWITCH,
    MOTION_SIDE_EYE,
} expression_motion_t;

typedef struct {
    const char *name;
    int height, width, curve, gaze_x, gaze_y, brow, asymmetry, shift;
    int brow_lift[2], mouth_tilt;
    int eye_offset[2], gaze_spread;
    int mouth_width, mouth_height, teeth_rows;
    bool wink, bounce, oval;
    bool small_pupils, tears;
    uint32_t tint;
    expression_motion_t motion;
} expression_t;

// Geometria do rosto V2, com variantes das emoções do primeiro protótipo.
static const expression_t EXPRESSIONS[] = {
    {.name="neutral", .height=71, .curve=2},
    {.name="listening", .height=78, .width=65, .gaze_x=3, .brow=-2},
    {.name="thinking", .height=70, .curve=2, .gaze_x=9, .gaze_y=-11, .brow_lift={0, 7},
     .shift=7, .motion=MOTION_THINKING},
    {.name="happy", .height=53, .curve=16},
    {.name="sad", .height=56, .curve=-14, .gaze_y=4, .brow=-7},
    {.name="angry", .height=52, .curve=-7, .brow=10, .tint=0xF79E8C},
    {.name="surprised", .height=85, .width=68, .brow=-2, .oval=true},
    {.name="talking", .height=68, .gaze_x=2},
    {.name="sleepy", .height=16, .curve=-3, .tint=CLR_SLEEP},
    {.name="confused", .height=76, .curve=-2, .gaze_x=-8, .asymmetry=15, .shift=-6,
     .brow_lift={8, 0}, .mouth_tilt=5},
    {.name="worried", .height=71, .curve=-9, .gaze_x=4, .gaze_y=5, .brow=-9},
    {.name="wink", .height=65, .curve=12, .wink=true},
    {.name="love", .height=77, .curve=12, .tint=0xFFA8CC, .bounce=true},
    {.name="playful", .height=65, .curve=13, .gaze_x=-8, .wink=true, .bounce=true},
    {.name="silly", .height=68, .curve=7, .gaze_x=4, .gaze_y=7, .asymmetry=18, .bounce=true},
    {.name="smirk", .height=56, .curve=10, .gaze_x=8, .asymmetry=8, .shift=8},
    {.name="working_hard", .height=67, .gaze_y=8, .brow_lift={3, 3}},
    {.name="excited", .height=81, .width=68, .curve=17, .gaze_y=-3, .bounce=true},
    {.name="cool", .height=40, .curve=5, .gaze_x=5, .shift=-5, .tint=0x57B8D4},
    {.name="cry", .height=48, .curve=-15, .gaze_y=8, .brow=-10, .bounce=true, .tint=0x7DBDEB},
    {.name="celebrate", .height=70, .width=65, .curve=18, .brow_lift={6, 6}, .tint=0xFFE58C,
     .motion=MOTION_CELEBRATE},
    {.name="look_around", .height=72, .curve=3, .motion=MOTION_LOOK_AROUND},
    {.name="eye_twitch", .height=82, .width=66, .curve=-4, .asymmetry=20, .shift=6,
     .brow_lift={6, 2}, .mouth_tilt=-4, .motion=MOTION_EYE_TWITCH},
    {.name="troll_grin", .height=51, .gaze_x=-10, .gaze_y=1, .asymmetry=9, .shift=8,
     .brow_lift={4, 8}, .mouth_width=126, .mouth_height=44, .teeth_rows=2},
    {.name="side_eye", .height=55, .curve=-4, .asymmetry=4, .gaze_y=3,
     .mouth_width=66, .motion=MOTION_SIDE_EYE},
    {.name="scheming", .height=58, .gaze_x=7, .gaze_y=-3, .asymmetry=3, .shift=-3,
     .brow_lift={8, 6}, .mouth_width=78, .mouth_height=27, .teeth_rows=1},
    {.name="wild_laugh", .height=77, .width=68, .gaze_y=-7, .gaze_spread=12,
     .eye_offset={6, -6}, .asymmetry=-6, .shift=5, .brow_lift={7, 10},
     .mouth_width=95, .mouth_height=56, .teeth_rows=1, .bounce=true},
    {.name="dazed", .height=73, .width=64, .gaze_spread=5, .eye_offset={6, -8}, .asymmetry=-8,
     .brow_lift={2, 9}, .small_pupils=true, .mouth_width=17, .mouth_height=13},
    {.name="delighted", .height=53, .gaze_x=11, .gaze_y=-8, .asymmetry=6, .shift=8,
     .brow_lift={9, 3}, .mouth_width=66, .mouth_height=38, .teeth_rows=1},
    {.name="skeptical", .height=46, .curve=-5, .gaze_x=8, .gaze_y=1, .asymmetry=7,
     .shift=11, .brow_lift={2, 7}, .mouth_width=57, .mouth_tilt=-6},
    {.name="tearful_smile", .height=58, .curve=8, .gaze_y=3, .brow=-7, .asymmetry=8, .shift=-3,
     .eye_offset={4, -2}, .mouth_width=91, .mouth_height=28, .teeth_rows=1, .tears=true},
    {.name="resigned", .height=49, .curve=-4, .gaze_y=7, .brow=-7, .asymmetry=4,
     .eye_offset={1, 4}, .mouth_width=44, .mouth_tilt=2},
};

const char *juvenal_face_expression_name(unsigned index)
{
    return index < sizeof(EXPRESSIONS) / sizeof(EXPRESSIONS[0]) ? EXPRESSIONS[index].name : NULL;
}

int juvenal_face_expression_id(const char *name)
{
    if (!name) return -1;
    for (unsigned i = 0; i < sizeof(EXPRESSIONS) / sizeof(EXPRESSIONS[0]); ++i)
        if (!strcmp(name, EXPRESSIONS[i].name)) return (int)i;
    return -1;
}

unsigned juvenal_face_reaction_duration_ms(int index)
{
    if (index >= 0 && juvenal_face_expression_name((unsigned)index) &&
        EXPRESSIONS[index].motion == MOTION_EYE_TWITCH)
        return TWITCH_GROUPS * TWITCH_GROUP_MS;
    return REACTION_DISPLAY_MS;
}

void juvenal_face_expression_set(int index, bool visual_only)
{
    taskENTER_CRITICAL(&s_event_mux);
    s_requested_expression = index >= 0 && juvenal_face_expression_name((unsigned)index) ? index : -1;
    s_requested_visual_only = visual_only;
    ++s_expression_revision;
    s_expression_presented = false;
    taskEXIT_CRITICAL(&s_event_mux);
}

bool juvenal_face_expression_presented(void)
{
    taskENTER_CRITICAL(&s_event_mux);
    const bool presented = s_expression_presented;
    taskEXIT_CRITICAL(&s_event_mux);
    return presented;
}
static face_pose_t s_pose = POSE_IDLE;   /* Somente task LVGL */
static unsigned s_applied_sleep_timeout_seconds;
static uint32_t s_pose_since;
static int64_t s_idle_since_us;
static uint32_t s_blink_at;
static uint32_t s_last_blink_start;
static uint32_t s_double_blink_at;
static uint32_t s_gaze_at;
static uint32_t s_brow_at;
static uint32_t s_mouth_at;
static float s_gaze_x, s_gaze_y;
static int s_target_x, s_target_y;
static int s_brow_offset;
static int s_mouth_offset;
static float s_audio_open;
static lv_obj_t *s_talking_mouth;

static lv_obj_t *s_screen;
static lv_obj_t *s_eyes[2];
static lv_obj_t *s_pupils[2];
static lv_obj_t *s_shines[2];
static lv_obj_t *s_tears[2];
static lv_obj_t *s_brows[2];
static lv_obj_t *s_mouth;
static lv_obj_t *s_expression_mouth;
static lv_obj_t *s_teeth[2][EXPRESSION_TEETH];
static lv_obj_t *s_ring;
static lv_obj_t *s_sparkles[2];

/* LVGL guarda os ponteiros recebidos: estes arrays precisam durar para sempre. */
static lv_point_precise_t s_mouth_pts[13];
static lv_point_precise_t s_brow_pts[2][2];
static const lv_point_precise_t SPARKLE_POINTS[] = {
    {7, 0}, {9, 5}, {14, 7}, {9, 9}, {7, 14}, {5, 9}, {0, 7}, {5, 5}, {7, 0},
};

void juvenal_face_event(juvenal_face_event_t event)
{
    /* Apenas uma troca de int em secao critica muito curta. Sem chamadas LVGL. */
    taskENTER_CRITICAL(&s_event_mux);
    if (event == JUVENAL_FACE_SOUND_WAKE) {
        /* Prioridade para eventos reais de wake e envio. */
        if (s_is_sleeping && s_event == 0) s_event = (int)event;
    } else {
        s_event = (int)event;
    }
    taskEXIT_CRITICAL(&s_event_mux);
}

void juvenal_face_set_paused(bool paused)
{
    taskENTER_CRITICAL(&s_event_mux);
    s_display_paused = paused;
    s_event = JUVENAL_FACE_IDLE;
    taskEXIT_CRITICAL(&s_event_mux);
}

bool juvenal_face_is_sleeping(void)
{
    taskENTER_CRITICAL(&s_event_mux);
    bool result = s_is_sleeping;
    taskEXIT_CRITICAL(&s_event_mux);
    return result;
}

static uint32_t random_between(uint32_t min, uint32_t max)
{
    /* RNG Espressif; chamamos somente para sortear os proximos intervalos. */
    return min + (esp_random() % (max - min + 1));
}

static int max_int(int a, int b) { return a > b ? a : b; }
static int min_int(int a, int b) { return a < b ? a : b; }

static void hide_obj(lv_obj_t *obj, bool hide)
{
    if (hide) lv_obj_add_flag(obj, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_remove_flag(obj, LV_OBJ_FLAG_HIDDEN);
}

static lv_obj_t *make_rect(lv_obj_t *parent, int x, int y, int w, int h,
                           uint32_t fill, int radius)
{
    lv_obj_t *obj = lv_obj_create(parent);
    if (!obj) return NULL;
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_radius(obj, radius, 0);
    lv_obj_set_style_bg_color(obj, lv_color_hex(fill), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void set_led(int r, int g, int b)
{
    juvenal_led_set_rgb((uint8_t)r, (uint8_t)g, (uint8_t)b);
}

static void update_led(uint32_t since_pose)
{
    switch (s_pose) {
    case POSE_WAKE: {
        /* 3 piscadas verdes: 90ms aceso / 95ms apagado. */
        const uint32_t step = since_pose / 185U;
        if (step < 3 && (since_pose % 185U) < 90U) set_led(0, 46, 7);
        else if (step < 3) set_led(0, 0, 0);
        else set_led(0, 10, 43); /* Azul enquanto escuta */
        break;
    }
    case POSE_LISTENING:
    case POSE_SENDING:
        set_led(0, 10, 43);
        break;
    case POSE_SUCCESS:
        set_led(0, 46, 8);
        break;
    case POSE_ERROR:
        set_led(52, 0, 0);
        break;
    case POSE_SOUND_WAKE:
        set_led(43, 22, 0); /* Nao altera o LED de espera */
        break;
    case POSE_SLEEP:
        set_led(12, 6, 0); /* Amarelo discreto */
        break;
    case POSE_IDLE:
    default:
        set_led(43, 22, 0); /* Amarelo aguardando */
        break;
    }
}

static void mouth_curve(int curve, int shift, int tilt, int lift, int width)
{
    for (int i = 0; i < 13; ++i) {
        int p = i - 6;
        s_mouth_pts[i].x = i * width / 12;
        s_mouth_pts[i].y = 20 + (curve * (36 - p * p)) / 36 + tilt * p / 6;
    }
    lv_line_set_points(s_mouth, s_mouth_pts, 13);
    lv_obj_set_pos(s_mouth, 120 - width / 2 + shift, 159 - lift);
}

static void brow_shape(int i, int y0, int y1, bool visible)
{
    s_brow_pts[i][0].x = 0;
    s_brow_pts[i][0].y = y0;
    s_brow_pts[i][1].x = 55;
    s_brow_pts[i][1].y = y1;
    lv_line_set_points(s_brows[i], s_brow_pts[i], 2);
    hide_obj(s_brows[i], !visible);
}

static void set_pose(face_pose_t pose, uint32_t now)
{
    s_pose = pose;
    s_pose_since = now;
    if (pose == POSE_IDLE) {
        s_idle_since_us = esp_timer_get_time();
        s_blink_at = now + random_between(1900, 4800);
        s_gaze_at = now + random_between(700, 1800);
        s_brow_at = now + random_between(1200, 3600);
        s_mouth_at = now + random_between(1400, 3100);
    }
    if (pose == POSE_WAKE || pose == POSE_SOUND_WAKE || pose == POSE_LISTENING) {
        s_target_x = 0;
        s_target_y = 0;
    }
    if (pose == POSE_WAKE) {
        s_double_blink_at = 0;
    }
}

static int eyelid_height(uint32_t elapsed, int normal_h)
{
    const uint32_t D = 170;
    if (elapsed >= D) return normal_h;
    if (elapsed < 65U) return normal_h - (int)((normal_h - 7) * elapsed / 65U);
    if (elapsed < 105U) return 7;
    return 7 + (int)((normal_h - 7) * (elapsed - 105U) / (D - 105U));
}

static int twitch_height(uint32_t elapsed, int open_height)
{
    const uint32_t phase = elapsed % TWITCH_GROUP_MS;
    const bool halfway = elapsed < TWITCH_GROUPS * TWITCH_GROUP_MS && phase < TWITCH_BURST_MS &&
                         phase % TWITCH_PULSE_MS < 100U;
    return halfway ? open_height / 2 : open_height;
}

static int look_around_x(uint32_t elapsed)
{
    if (elapsed < 300U) return -12 * (int)elapsed / 300;
    if (elapsed < 550U) return -12;
    if (elapsed < 1050U) return -12 + 24 * (int)(elapsed - 550U) / 500;
    if (elapsed < 1300U) return 12;
    if (elapsed < 1600U) return 12 - 12 * (int)(elapsed - 1300U) / 300;
    return 0;
}

static int celebration_lift(uint32_t elapsed)
{
    const uint32_t lead_in_ms = 100, spacing_ms = 600, hop_ms = 400;
    if (elapsed < lead_in_ms || elapsed >= lead_in_ms + 2 * spacing_ms) return 0;
    const uint32_t phase = (elapsed - lead_in_ms) % spacing_ms;
    if (phase >= hop_ms) return 0;
    return (int)(4U * 12U * phase * (hop_ms - phase) / (hop_ms * hop_ms));
}

bool juvenal_face_set_sleep_timeout(unsigned seconds)
{
    if (seconds == 0 || seconds > JUVENAL_FACE_SLEEP_TIMEOUT_MAX_SECONDS) return false;
    taskENTER_CRITICAL(&s_event_mux);
    s_sleep_timeout_seconds = seconds;
    taskEXIT_CRITICAL(&s_event_mux);
    return true;
}

unsigned juvenal_face_get_sleep_timeout(void)
{
    taskENTER_CRITICAL(&s_event_mux);
    const unsigned seconds = s_sleep_timeout_seconds;
    taskEXIT_CRITICAL(&s_event_mux);
    return seconds;
}

static void update_pose(uint32_t now)
{
    const uint32_t elapsed = now - s_pose_since;
    if (s_pose == POSE_WAKE && elapsed >= WAKE_SURPRISE_MS) set_pose(POSE_LISTENING, now);
    else if (s_pose == POSE_SOUND_WAKE && elapsed >= 760U) set_pose(POSE_IDLE, now);
    else if ((s_pose == POSE_SUCCESS || s_pose == POSE_ERROR) &&
             elapsed >= RESULT_DISPLAY_MS) set_pose(POSE_IDLE, now);
    else if (s_pose == POSE_IDLE) {
        const int64_t idle_us = esp_timer_get_time() - s_idle_since_us;
        if (idle_us >= (int64_t)s_applied_sleep_timeout_seconds * 1000000) {
            set_pose(POSE_SLEEP, now);
            ESP_LOGI(TAG, "Repouso visual iniciado; inatividade_ms=%" PRId64 " limite_s=%u",
                     idle_us / 1000, s_applied_sleep_timeout_seconds);
        }
    }
}

static void update_idle_random(uint32_t now)
{
    if (s_pose != POSE_IDLE) return;
    if ((int32_t)(now - s_gaze_at) >= 0) {
        static const int positions[][2] = {
            {0, 0}, {0, 0}, {-8, 0}, {8, 1}, {-6, -5}, {5, -6},
            {0, -7}, {-3, 3}, {3, 2}
        };
        unsigned index = (unsigned)(esp_random() % (sizeof(positions) / sizeof(positions[0])));
        s_target_x = positions[index][0];
        s_target_y = positions[index][1];
        s_gaze_at = now + random_between(1500, 4300);
    }
    if ((int32_t)(now - s_brow_at) >= 0) {
        s_brow_offset = (int)(esp_random() % 5U) - 2;
        s_brow_at = now + random_between(1600, 5100);
    }
    if ((int32_t)(now - s_mouth_at) >= 0) {
        s_mouth_offset = (int)(esp_random() % 5U) - 2;
        s_mouth_at = now + random_between(1700, 4100);
    }
    /* Piscar com duracao variavel, e ocasionalmente uma piscada dupla. */
    if ((int32_t)(now - s_blink_at) >= 0) {
        if (esp_random() % 7U == 0U) s_double_blink_at = s_blink_at + 220U;
        s_blink_at = now + random_between(2600, 6900);
    }
}

static void draw_tears(int i, int x, int y, int width, int height,
                       const expression_t *expression, uint32_t elapsed)
{
    const bool tears = expression && expression->tears && height >= 22;
    hide_obj(s_tears[i], !tears);
    if (tears) {
        const int drop = (int)((elapsed + (uint32_t)i * 250U) % 800U / 60U);
        lv_obj_set_pos(s_tears[i], x + width / 2 + (i ? 6 : -8), y + height - 7 + drop);
    }
}

static void draw_expression_mouth(const expression_t *expression, int lift, bool speaking, int opening)
{
    const int width = expression->mouth_width;
    int height = expression->mouth_height;
    if (speaking) height = height * (52 + opening) / 78;
    lv_obj_set_pos(s_expression_mouth, 120 - width / 2 + expression->shift, 182 - height / 2 - lift);
    lv_obj_set_size(s_expression_mouth, width, height);

    const int pitch = width * 3 / (5 * EXPRESSION_TEETH);
    const int start = (width - pitch * EXPRESSION_TEETH) / 2;
    const int tooth_height = max_int(3, height / 5);
    for (int row = 0; row < 2; ++row) {
        for (int tooth = 0; tooth < EXPRESSION_TEETH; ++tooth) {
            lv_obj_t *part = s_teeth[row][tooth];
            const bool visible = row < expression->teeth_rows;
            hide_obj(part, !visible);
            if (visible) {
                const int arch = abs(tooth - EXPRESSION_TEETH / 2);
                const int top = height / 5 + arch;
                const int y = row == 0 ? top : height - top - tooth_height;
                lv_obj_set_pos(part, start + tooth * pitch, y);
                lv_obj_set_size(part, pitch - 2, tooth_height);
            }
        }
    }
}

static void animate_face(uint32_t now, bool paused)
{
    const face_pose_t pose = paused ? POSE_SLEEP : s_pose;
    if (!paused) update_idle_random(now);
    int eye_w = 63;
    int eye_h = 71;
    int eye_y = 72;
    int brow_y = 8;
    int mouth = 2;
    int mouth_shift = 0;
    int mouth_tilt = 0;
    int face_lift = 0;
    int gx = 0, gy = 0;
    bool show_brows = true;
    bool sad_brows = false;
    bool sleeping = false;
    bool wink_left = false;
    const expression_t *expression = !paused && s_expression >= 0 ? &EXPRESSIONS[s_expression] : NULL;
    const uint32_t elapsed = now - s_pose_since;
    const uint32_t face_elapsed = now - s_expression_since;
    const bool eye_twitch = expression && expression->motion == MOTION_EYE_TWITCH;

    /* Movimento ocular continuo por aproximacao, sem saltos mecanicos. */
    if (pose == POSE_IDLE) {
        s_gaze_x += ((float)s_target_x - s_gaze_x) * 0.19f;
        s_gaze_y += ((float)s_target_y - s_gaze_y) * 0.19f;
        gx = (int)(s_gaze_x + (s_gaze_x >= 0 ? 0.5f : -0.5f));
        gy = (int)(s_gaze_y + (s_gaze_y >= 0 ? 0.5f : -0.5f));
        brow_y += s_brow_offset;
        mouth = 2 + s_mouth_offset;
        mouth_shift = s_mouth_offset / 2;
    } else {
        s_gaze_x *= 0.65f;
        s_gaze_y *= 0.65f;
        gx = (int)s_gaze_x;
        gy = (int)s_gaze_y;
    }

    switch (pose) {
    case POSE_SLEEP:
        sleeping = true;
        show_brows = false;
        eye_h = 7;
        eye_y = 107;
        mouth = 1;
        break;
    case POSE_SOUND_WAKE:
        eye_w = 65;
        eye_h = 80;
        eye_y = 65;
        brow_y = 0;
        gx = (elapsed / 90U) % 2U ? 4 : -4; /* Leve sustinho */
        mouth = 0;
        break;
    case POSE_WAKE:
        eye_w = 66;
        eye_h = 84;
        eye_y = 63;
        brow_y = 1;
        mouth = 0; /* Sustinho sem abrir a boca */
        break;
    case POSE_LISTENING:
        eye_h = 76;
        eye_y = 68;
        brow_y = 3;
        mouth = 1;
        break;
    case POSE_SENDING:
        eye_h = 68;
        eye_y = 74;
        gx = 0;
        gy = -3;
        brow_y = 9;
        mouth = 0;
        break;
    case POSE_SUCCESS:
        eye_h = 63;
        eye_y = 77;
        mouth = 13;
        brow_y = 5;
        wink_left = elapsed >= 180U && elapsed < 420U;
        break;
    case POSE_ERROR:
        eye_h = 57;
        eye_y = 79;
        mouth = -11;
        sad_brows = true;
        break;
    case POSE_IDLE:
    default:
        break;
    }

    if (expression) {
        eye_h = expression->height;
        eye_w = expression->width ? expression->width : 63;
        eye_y = 107 - eye_h / 2 + (expression->bounce && (face_elapsed / 130U) % 2U ? 3 : 0);
        gx = expression->gaze_x + (s_expression == 0 ? (int)s_gaze_x : 0);
        gy = expression->gaze_y + (s_expression == 0 ? (int)s_gaze_y : 0);
        brow_y = 8;
        mouth = expression->curve;
        mouth_shift = expression->shift;
        mouth_tilt = expression->mouth_tilt;
        sleeping = eye_h < 22;
        show_brows = !sleeping;
        sad_brows = false;
        wink_left = expression->wink && face_elapsed % 1250U < 310U;
        switch (expression->motion) {
        case MOTION_THINKING:
            if (face_elapsed < 400U) {
                gx = gx * (int)face_elapsed / 400;
                gy = gy * (int)face_elapsed / 400;
            }
            break;
        case MOTION_CELEBRATE:
            face_lift = celebration_lift(face_elapsed);
            eye_y -= face_lift;
            break;
        case MOTION_LOOK_AROUND:
            gx = look_around_x(face_elapsed);
            break;
        case MOTION_SIDE_EYE:
            gx = look_around_x(face_elapsed % 1800U);
            mouth_shift = gx;
            mouth_tilt = gx / 2;
            break;
        default:
            break;
        }
    }

    int blink_h = eye_h;
    if (expression && !sleeping) {
        if (!eye_twitch) {
            const uint32_t blink = (face_elapsed + 1600U) % 3100U;
            if (blink < 170U) blink_h = eyelid_height(blink, eye_h);
        }
    } else if (pose == POSE_IDLE) {
        /* Atualizacao de blink: janela em torno do ultimo disparo.
           s_blink_at aponta para a PROXIMA piscada, por isso precisamos
           guardar inicio da ultima em variavel separada (abaixo). */
        if (s_last_blink_start && now - s_last_blink_start < 170U)
            blink_h = eyelid_height(now - s_last_blink_start, eye_h);
        if (s_double_blink_at && (int32_t)(now - s_double_blink_at) >= 0 &&
            now - s_double_blink_at < 170U)
            blink_h = eyelid_height(now - s_double_blink_at, eye_h);
    }

    for (int i = 0; i < 2; ++i) {
        int this_h = (wink_left && i == 0) ? 7 : blink_h;
        if (expression && !sleeping && !wink_left && i == 1)
            this_h = max_int(7, this_h - expression->asymmetry);
        const bool twitching_eye = eye_twitch && i == 1;
        const int this_w = twitching_eye ? eye_w - 8 : eye_w;
        if (twitching_eye) this_h = twitch_height(face_elapsed, this_h);
        const int this_x = (i == 0 ? 42 : 135) + (eye_w - this_w) / 2;
        const int this_y = eye_y + (eye_h - this_h) / 2 + (expression ? expression->eye_offset[i] : 0);
        lv_obj_set_pos(s_eyes[i], this_x, this_y);
        lv_obj_set_size(s_eyes[i], this_w, this_h);
        const bool small_pupils = expression && expression->small_pupils;
        const bool pupils_visible = !sleeping && this_h >= 22;
        hide_obj(s_pupils[i], !pupils_visible);
        hide_obj(s_shines[i], !pupils_visible || small_pupils);
        if (pupils_visible) {
            const int spread = expression ? expression->gaze_spread : 0;
            const int pupil_w = small_pupils ? 9 : 17;
            const int pupil_h = small_pupils ? 11 : 25;
            const int px = min_int(this_w - pupil_w - 4,
                                   max_int(3, this_w / 2 - pupil_w / 2 + gx + (i ? spread : -spread)));
            const int py = min_int(this_h - pupil_h - 5,
                                   max_int(2, this_h / 2 - (small_pupils ? 5 : 10) + gy));
            lv_obj_set_size(s_pupils[i], pupil_w, pupil_h);
            lv_obj_set_pos(s_pupils[i], px, py);
            lv_obj_set_pos(s_shines[i], px + 3, py + 3);
        }
        draw_tears(i, this_x, this_y, this_w, this_h, expression, face_elapsed);
        lv_obj_set_y(s_brows[i], BROW_TOP - face_lift);
        if (expression) {
            const int slope = i ? -expression->brow : expression->brow;
            const int y = brow_y - expression->brow_lift[i];
            brow_shape(i, y - slope, y + slope, show_brows);
        } else if (sad_brows) {
            if (i == 0) brow_shape(i, 17, 3, true);
            else brow_shape(i, 3, 17, true);
        } else {
            brow_shape(i, brow_y, brow_y, show_brows);
        }
        hide_obj(s_sparkles[i], face_lift < 4);
    }
    const uint32_t color = expression && expression->tint ? expression->tint : sleeping ? CLR_SLEEP : CLR_EYES;
    lv_obj_set_style_bg_color(s_eyes[0], lv_color_hex(color), 0);
    lv_obj_set_style_bg_color(s_eyes[1], lv_color_hex(color), 0);
    lv_obj_set_style_line_color(s_mouth, lv_color_hex(!expression && pose == POSE_ERROR ? CLR_SAD : CLR_MOUTH), 0);
    bool playing = false;
    const unsigned amplitude = paused ? 0 : juvenal_speaker_played_level(&playing);
    float target = amplitude < 80 ? 0.0f : (float)amplitude / 6000.0f;
    if (target > 1.0f) target = 1.0f;
    if (!playing) s_audio_open = 0.0f;
    else s_audio_open += (target - s_audio_open) * (target > s_audio_open ? 0.70f : 0.45f);
    const int opening = (int)(s_audio_open * 26.0f);
    const bool oval = !playing && expression && expression->oval && s_expression_visual_only;
    const bool open = oval || (playing && opening > 1);
    const bool shaped_mouth = expression && expression->mouth_height > 0;
    hide_obj(s_mouth, open || shaped_mouth);
    hide_obj(s_talking_mouth, !open || shaped_mouth);
    hide_obj(s_expression_mouth, !shaped_mouth);
    if (shaped_mouth) {
        draw_expression_mouth(expression, face_lift, playing, opening);
    } else if (open) {
        const int width = oval ? 29 : 40 + opening;
        const int height = oval ? 33 : opening + 3;
        lv_obj_set_size(s_talking_mouth, width, height);
        lv_obj_set_pos(s_talking_mouth, 120 - width / 2, 179 - (oval ? height : opening) / 2 - face_lift);
    }
    if (!open && !shaped_mouth) {
        const int width = expression && expression->mouth_width ? expression->mouth_width : 72;
        mouth_curve(mouth, mouth_shift, mouth_tilt, face_lift, width);
    }
}

static void face_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    const uint32_t now = lv_tick_get();
    taskENTER_CRITICAL(&s_event_mux);
    const int event = s_event;
    s_event = 0;
    const bool paused = s_display_paused;
    const unsigned revision = s_expression_revision;
    const int expression = s_requested_expression;
    const bool visual_only = s_requested_visual_only;
    const unsigned sleep_timeout_seconds = s_sleep_timeout_seconds;
    taskEXIT_CRITICAL(&s_event_mux);
    if (revision != s_rendered_revision) {
        s_expression = expression;
        s_expression_visual_only = visual_only;
        s_expression_since = now;
        s_rendered_revision = revision;
    }
    if (event != 0) {
        switch (event) {
        case JUVENAL_FACE_WAKE: set_pose(POSE_WAKE, now); break;
        case JUVENAL_FACE_SOUND_WAKE:
            if (s_pose == POSE_SLEEP) set_pose(POSE_SOUND_WAKE, now);
            break;
        case JUVENAL_FACE_TEST_RECORDING:
        case JUVENAL_FACE_LISTENING: set_pose(POSE_LISTENING, now); break;
        case JUVENAL_FACE_IDLE: set_pose(POSE_IDLE, now); break;
        case JUVENAL_FACE_SENDING: set_pose(POSE_SENDING, now); break;
        case JUVENAL_FACE_SUCCESS: set_pose(POSE_SUCCESS, now); break;
        case JUVENAL_FACE_ERROR: set_pose(POSE_ERROR, now); break;
        default: break;
        }
    }
    if (sleep_timeout_seconds != s_applied_sleep_timeout_seconds) {
        s_applied_sleep_timeout_seconds = sleep_timeout_seconds;
        if (s_pose == POSE_SLEEP) set_pose(POSE_IDLE, now);
        else if (s_pose == POSE_IDLE) s_idle_since_us = esp_timer_get_time();
    }
    /* A ultima piscada e atualizada somente ao agendar a proxima. */
    if (!paused && s_pose == POSE_IDLE && (int32_t)(now - s_blink_at) >= 0) {
        s_last_blink_start = now;
    }
    if (!paused) update_pose(now);
    taskENTER_CRITICAL(&s_event_mux);
    s_is_sleeping = !paused && s_expression < 0 && s_pose == POSE_SLEEP;
    taskEXIT_CRITICAL(&s_event_mux);
    animate_face(now, paused);
    taskENTER_CRITICAL(&s_event_mux);
    if (!paused && s_expression >= 0 && s_expression_revision == revision)
        s_expression_presented = true;
    taskEXIT_CRITICAL(&s_event_mux);
    update_led(now - s_pose_since);
}

static bool show_face(void)
{
    s_screen = lv_screen_active();
    if (!s_screen) return false;
    lv_obj_set_style_bg_color(s_screen, lv_color_hex(CLR_BG), 0);
    lv_obj_set_style_bg_opa(s_screen, LV_OPA_COVER, 0);
    lv_obj_remove_flag(s_screen, LV_OBJ_FLAG_SCROLLABLE);

    s_ring = lv_obj_create(s_screen);
    if (!s_ring) return false;
    lv_obj_remove_style_all(s_ring);
    lv_obj_set_size(s_ring, 216, 216);
    lv_obj_center(s_ring);
    lv_obj_set_style_radius(s_ring, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_ring, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_color(s_ring, lv_color_hex(CLR_OUTLINE), 0);
    lv_obj_set_style_border_width(s_ring, 3, 0);
    lv_obj_remove_flag(s_ring, LV_OBJ_FLAG_SCROLLABLE);
    if (!make_rect(s_screen, 116, 19, 8, 8, CLR_ACCENT, LV_RADIUS_CIRCLE)) return false;

    for (int i = 0; i < 2; ++i) {
        s_eyes[i] = make_rect(s_screen, i ? 135 : 42, 72, 63, 71, CLR_EYES, 25);
        if (!s_eyes[i]) return false;
        s_pupils[i] = make_rect(s_eyes[i], 23, 25, 17, 25, CLR_PUPIL, LV_RADIUS_CIRCLE);
        s_shines[i] = make_rect(s_eyes[i], 25, 28, 6, 7, CLR_SHINE, LV_RADIUS_CIRCLE);
        s_tears[i] = make_rect(s_screen, 0, 0, 5, 16, 0x79C6EF, LV_RADIUS_CIRCLE);
        if (!s_pupils[i] || !s_shines[i] || !s_tears[i]) return false;
        hide_obj(s_tears[i], true);
        s_brows[i] = lv_line_create(s_screen);
        if (!s_brows[i]) return false;
        lv_obj_set_style_line_color(s_brows[i], lv_color_hex(CLR_ACCENT), 0);
        lv_obj_set_style_line_width(s_brows[i], 5, 0);
        lv_obj_set_style_line_rounded(s_brows[i], true, 0);
        brow_shape(i, 8, 8, true);
        lv_obj_set_pos(s_brows[i], i ? 139 : 46, BROW_TOP);
        s_sparkles[i] = lv_line_create(s_screen);
        if (!s_sparkles[i]) return false;
        lv_line_set_points(s_sparkles[i], SPARKLE_POINTS,
                           sizeof(SPARKLE_POINTS) / sizeof(SPARKLE_POINTS[0]));
        lv_obj_set_style_line_color(s_sparkles[i], lv_color_hex(0xFFE58C), 0);
        lv_obj_set_style_line_width(s_sparkles[i], 2, 0);
        lv_obj_set_pos(s_sparkles[i], i ? 207 : 22, i ? 65 : 78);
        hide_obj(s_sparkles[i], true);
    }

    s_mouth = lv_line_create(s_screen);
    if (!s_mouth) return false;
    lv_obj_set_style_line_color(s_mouth, lv_color_hex(CLR_MOUTH), 0);
    lv_obj_set_style_line_width(s_mouth, 6, 0);
    lv_obj_set_style_line_rounded(s_mouth, true, 0);
    mouth_curve(2, 0, 0, 0, 72);
    s_talking_mouth = make_rect(s_screen, 100, 178, 40, 3, CLR_MOUTH, LV_RADIUS_CIRCLE);
    if (!s_talking_mouth) return false;
    hide_obj(s_talking_mouth, true);
    s_expression_mouth = make_rect(s_screen, 92, 165, 56, 30, CLR_PUPIL, LV_RADIUS_CIRCLE);
    if (!s_expression_mouth) return false;
    lv_obj_set_style_border_color(s_expression_mouth, lv_color_hex(CLR_MOUTH), 0);
    lv_obj_set_style_border_width(s_expression_mouth, 2, 0);
    for (int row = 0; row < 2; ++row) {
        for (int tooth = 0; tooth < EXPRESSION_TEETH; ++tooth) {
            s_teeth[row][tooth] = make_rect(s_expression_mouth, 0, 0, 5, 5, CLR_MOUTH, 2);
            if (!s_teeth[row][tooth]) return false;
        }
    }
    hide_obj(s_expression_mouth, true);

    /* Sem label inferior: somente rosto, aro e ponto decorativo superior. */
    const uint32_t now = lv_tick_get();
    s_applied_sleep_timeout_seconds = juvenal_face_get_sleep_timeout();
    set_pose(POSE_IDLE, now);
    return lv_timer_create(face_timer_cb, TICK_MS, NULL) != NULL;
}

#define FACE_INIT_CHECK(call) do { esp_err_t result = (call); if (result != ESP_OK) { ESP_LOGE(TAG, "Inicializacao da face: %s", esp_err_to_name(result)); return result; } } while (0)

esp_err_t juvenal_face_neutral_init(void)
{
    ESP_LOGI(TAG, "Iniciando rosto vivo GC9A01 + WS2812 GPIO48");
    esp_lcd_panel_io_handle_t io = NULL;
    esp_lcd_panel_handle_t panel = NULL;
    const spi_bus_config_t bus = {
        .sclk_io_num = LCD_PIN_SCLK, .mosi_io_num = LCD_PIN_MOSI,
        .miso_io_num = -1, .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * LCD_BUFFER_LINES * 2 + 64,
    };
    FACE_INIT_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = LCD_PIN_CS, .dc_gpio_num = LCD_PIN_DC,
        .spi_mode = 0, .pclk_hz = LCD_CLOCK_HZ, .trans_queue_depth = 10,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8,
    };
    FACE_INIT_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &io));
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = LCD_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    FACE_INIT_CHECK(esp_lcd_new_panel_gc9a01(io, &panel_cfg, &panel));
    FACE_INIT_CHECK(esp_lcd_panel_reset(panel));
    FACE_INIT_CHECK(esp_lcd_panel_init(panel));
    FACE_INIT_CHECK(esp_lcd_panel_invert_color(panel, true));
    FACE_INIT_CHECK(esp_lcd_panel_disp_on_off(panel, true));

    const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    FACE_INIT_CHECK(lvgl_port_init(&port_cfg));
    const lvgl_port_display_cfg_t display_cfg = {
        .io_handle = io, .panel_handle = panel,
        .buffer_size = LCD_W * LCD_BUFFER_LINES,
        .double_buffer = true, .hres = LCD_W, .vres = LCD_H,
        .monochrome = false, .color_format = LV_COLOR_FORMAT_RGB565,
        .rotation = { .swap_xy = false, .mirror_x = true, .mirror_y = false },
        .flags = { .buff_dma = true, .swap_bytes = true },
    };
    lv_display_t *display = lvgl_port_add_disp(&display_cfg);
    FACE_INIT_CHECK(display ? ESP_OK : ESP_ERR_NO_MEM);
    if (!lvgl_port_lock(5000)) {
        ESP_LOGE(TAG, "Falha no mutex LVGL");
        return ESP_ERR_TIMEOUT;
    }
    const bool created = show_face();
    lvgl_port_unlock();
    FACE_INIT_CHECK(created ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_LOGI(TAG, "Rosto vivo inicializado; repouso apos %u s", juvenal_face_get_sleep_timeout());
    return ESP_OK;
}
