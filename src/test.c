#include "vmsys.h"
#include "vmio.h"
#include "vmgraph.h"
#include "vmchset.h"
#include "vmstdlib.h"
#include "vmres.h"
#include "vmlog.h"
#include "vmtimer.h"
#include "vmdcl.h"
#include "vmalert.h"
#include <stdio.h>
#include <string.h>

/* Screen dimensions for Nokia 230 */
#define SCR_W 240
#define SCR_H 320

/* RGB565 High-Contrast Dark Theme Colors */
#define COL_BG      VM_COLOR_888_TO_565(18, 18, 18)
#define COL_PANEL   VM_COLOR_888_TO_565(32, 34, 38)
#define COL_TEXT    VM_COLOR_888_TO_565(240, 240, 240)
#define COL_MUTED   VM_COLOR_888_TO_565(150, 155, 165)
#define COL_ACCENT  VM_COLOR_888_TO_565(46, 204, 113)   /* Green: Running */
#define COL_OVER    VM_COLOR_888_TO_565(231, 76, 60)    /* Red/Amber: Overtime */
#define COL_PAUSE   VM_COLOR_888_TO_565(241, 196, 15)   /* Yellow: Paused */
#define COL_SEL     VM_COLOR_888_TO_565(41, 128, 185)   /* Blue: Menu highlight */

/* App States */
typedef enum {
    ST_MAIN_MENU = 0,
    ST_CATEGORY_MENU,
    ST_FORMAT_MENU,
    ST_PRESET_MIN_MENU,
    ST_RUNNING,
    ST_PAUSE_MENU,
    ST_HISTORY
} AppState;

/* Categories */
static const char* g_categories[] = {
    "Polity",
    "Practice Qs",
    "Reading / Notes",
    "Tea Break",
    "Workout"
};
#define NUM_CATEGORIES 5

/* Pause Reasons */
static const char* g_pause_reasons[] = {
    "Quick Pause",
    "Tea / Water Break",
    "Phone / Errand"
};
#define NUM_PAUSE_REASONS 3

/* Preset Timer Minutes */
static const int g_preset_mins[] = { 10, 15, 20, 25, 45, 50, 60 };
#define NUM_PRESET_MINS 7

/* Globals */
static VMINT g_layer_hdl = -1;
static VMUINT8* g_buf = NULL;
static VMINT g_timer_id = -1;

static AppState g_state = ST_MAIN_MENU;
static int g_menu_idx = 0;

/* Session state */
static char g_cur_cat[32] = "Simple";
static int g_is_countdown = 1;       /* 1 = Timer, 0 = Stopwatch */
static int g_target_sec = 1200;      /* Target seconds for countdown */
static int g_elapsed_sec = 0;        /* Total active seconds */
static int g_is_paused = 0;          /* 1 = Paused */
static int g_alerted_overtime = 0;   /* Beep once when hitting 00:00 */

/* Pause tracking */
static int g_pause_sec = 0;
static char g_cur_pause_reason[32] = "Quick Pause";

/* History viewer buffer */
static char g_hist_lines[10][64];
static int g_hist_count = 0;

/* Forward declarations */
static void handle_sysevt(VMINT message, VMINT param);
static void handle_keyevt(VMINT event, VMINT keycode);
static void on_tick(VMINT tid);
static void render(void);
static void log_to_file(const char* line);
static void load_history(void);

/* Entry point */
void vm_main(void) {
    vm_reg_sysevt_callback(handle_sysevt);
    vm_reg_keyboard_callback(handle_keyevt);
}

/* Helper: Draw ASCII string at (x, y) */
static void draw_str(int x, int y, const char* str, VMUINT16 color) {
    VMWCHAR wstr[128];
    vm_ascii_to_ucs2(wstr, 256, (VMSTR)str);
    vm_graphic_textout(g_buf, x, y, wstr, vm_wstrlen(wstr), color);
}

/* Helper: Format MM:SS or HH:MM:SS */
static void fmt_time(int total_sec, char* out) {
    int h = total_sec / 3600;
    int m = (total_sec % 3600) / 60;
    int s = total_sec % 60;
    if (h > 0) {
        sprintf(out, "%02d:%02d:%02d", h, m, s);
    } else {
        sprintf(out, "%02d:%02d", m, s);
    }
}

/* Save line to E:\study_log.txt (or fallback drive) */
static void log_to_file(const char* line) {
    VMWCHAR path[64];
    VMFILE f;
    VMUINT written = 0;
    char full[160];
    vm_time_t t;
    vm_get_time(&t);

    sprintf(full, "%04d-%02d-%02d %02d:%02d | %s\r\n",
            t.year, t.mon, t.day, t.hour, t.min, line);

    vm_ascii_to_ucs2(path, 128, (VMSTR)"E:\\study_log.txt");
    f = vm_file_open(path, MODE_APPEND, FALSE);
    if (f < 0) {
        f = vm_file_open(path, MODE_CREATE_ALWAYS_WRITE, FALSE);
    }
    if (f >= 0) {
        vm_file_write(f, full, strlen(full), &written);
        vm_file_close(f);
    }
}

/* Load last 10 lines from E:\study_log.txt */
static void load_history(void) {
    VMWCHAR path[64];
    VMFILE f;
    char raw[1024];
    VMUINT read_bytes = 0;
    char* p;

    g_hist_count = 0;
    memset(raw, 0, sizeof(raw));
    vm_ascii_to_ucs2(path, 128, (VMSTR)"E:\\study_log.txt");
    f = vm_file_open(path, MODE_READ, FALSE);
    if (f < 0) return;

    vm_file_read(f, raw, sizeof(raw) - 1, &read_bytes);
    vm_file_close(f);

    p = strtok(raw, "\r\n");
    while (p != NULL && g_hist_count < 10) {
        strncpy(g_hist_lines[g_hist_count], p, 63);
        g_hist_lines[g_hist_count][63] = '\0';
        g_hist_count++;
        p = strtok(NULL, "\r\n");
    }
}

/* Save current session & return to main menu */
static void finish_session(const char* status) {
    char line[128];
    char dur[16];
    char ot[16];

    if (g_timer_id >= 0) {
        vm_delete_timer(g_timer_id);
        g_timer_id = -1;
    }

    if (g_is_paused && g_pause_sec > 0) {
        char p_dur[16];
        fmt_time(g_pause_sec, p_dur);
        sprintf(line, "[Pause] %s | %s | (%s)", g_cur_pause_reason, p_dur, g_cur_cat);
        log_to_file(line);
    }

    fmt_time(g_elapsed_sec, dur);
    if (g_is_countdown) {
        int extra = g_elapsed_sec - g_target_sec;
        if (extra > 0) {
            fmt_time(extra, ot);
            sprintf(line, "%s | Timer %dm | Total: %s (+%s OT) | %s",
                    g_cur_cat, g_target_sec / 60, dur, ot, status);
        } else {
            sprintf(line, "%s | Timer %dm | Total: %s | %s",
                    g_cur_cat, g_target_sec / 60, dur, status);
        }
    } else {
        sprintf(line, "%s | Stopwatch | Total: %s | %s", g_cur_cat, dur, status);
    }
    log_to_file(line);

    g_is_paused = 0;
    g_pause_sec = 0;
    g_state = ST_MAIN_MENU;
    g_menu_idx = 0;
    render();
}

/* 1-second timer callback */
static void on_tick(VMINT tid) {
    if (g_state == ST_RUNNING) {
        if (!g_is_paused) {
            g_elapsed_sec++;
            if (g_is_countdown && g_elapsed_sec == g_target_sec && !g_alerted_overtime) {
                g_alerted_overtime = 1;
                /* Vibrate / beep alert if supported */
                vm_switch_power_saving_mode(turn_off_mode);
            }
        } else {
            g_pause_sec++;
        }
        render();
    } else if (g_state == ST_PAUSE_MENU) {
        g_pause_sec++;
        render();
    }
}

/* Draw bottom soft-key bar */
static void draw_softkeys(const char* left, const char* right) {
    vm_graphic_fill_rect(g_buf, 0, SCR_H - 28, SCR_W, 28, COL_PANEL, COL_PANEL);
    draw_str(10, SCR_H - 22, left, COL_TEXT);
    draw_str(SCR_W - 85, SCR_H - 22, right, COL_TEXT);
}

/* Render current screen */
static void render(void) {
    char tmp[64];
    int i, y;

    if (g_layer_hdl < 0) return;
    g_buf = vm_graphic_get_layer_buffer(g_layer_hdl);
    if (!g_buf) return;

    /* Clear background */
    vm_graphic_fill_rect(g_buf, 0, 0, SCR_W, SCR_H, COL_BG, COL_BG);

    /* Top Header */
    vm_graphic_fill_rect(g_buf, 0, 0, SCR_W, 34, COL_PANEL, COL_PANEL);
    draw_str(10, 9, "STUDY TIMER", COL_ACCENT);

    if (g_state == ST_MAIN_MENU) {
        const char* items[] = { "1. Simple Timer", "2. Study / Activity", "3. History", "4. Exit" };
        y = 60;
        for (i = 0; i < 4; i++) {
            if (i == g_menu_idx) {
                vm_graphic_fill_rect(g_buf, 12, y - 4, SCR_W - 24, 30, COL_SEL, COL_SEL);
            }
            draw_str(22, y + 3, items[i], COL_TEXT);
            y += 40;
        }
        draw_softkeys("Select", "Exit");
    }
    else if (g_state == ST_CATEGORY_MENU) {
        draw_str(12, 42, "Select Activity:", COL_MUTED);
        y = 68;
        for (i = 0; i < NUM_CATEGORIES; i++) {
            if (i == g_menu_idx) {
                vm_graphic_fill_rect(g_buf, 12, y - 4, SCR_W - 24, 28, COL_SEL, COL_SEL);
            }
            draw_str(22, y + 2, g_categories[i], COL_TEXT);
            y += 34;
        }
        draw_softkeys("Select", "Back");
    }
    else if (g_state == ST_FORMAT_MENU) {
        const char* fmts[] = { "1. Countdown Timer", "2. Stopwatch (Count-Up)" };
        sprintf(tmp, "Task: %s", g_cur_cat);
        draw_str(12, 42, tmp, COL_MUTED);
        y = 80;
        for (i = 0; i < 2; i++) {
            if (i == g_menu_idx) {
                vm_graphic_fill_rect(g_buf, 12, y - 4, SCR_W - 24, 32, COL_SEL, COL_SEL);
            }
            draw_str(22, y + 4, fmts[i], COL_TEXT);
            y += 46;
        }
        draw_softkeys("Select", "Back");
    }
    else if (g_state == ST_PRESET_MIN_MENU) {
        draw_str(12, 42, "Select Minutes:", COL_MUTED);
        y = 66;
        for (i = 0; i < NUM_PRESET_MINS; i++) {
            sprintf(tmp, "%d minutes", g_preset_mins[i]);
            if (i == g_menu_idx) {
                vm_graphic_fill_rect(g_buf, 12, y - 3, SCR_W - 24, 26, COL_SEL, COL_SEL);
            }
            draw_str(22, y + 2, tmp, COL_TEXT);
            y += 30;
        }
        draw_softkeys("Start", "Back");
    }
    else if (g_state == ST_RUNNING) {
        char clock_str[24];
        VMUINT16 clock_col = COL_ACCENT;

        sprintf(tmp, "TASK: %s", g_cur_cat);
        draw_str(12, 46, tmp, COL_TEXT);

        if (g_is_countdown) {
            int diff = g_target_sec - g_elapsed_sec;
            sprintf(tmp, "MODE: TIMER %dm", g_target_sec / 60);
            draw_str(12, 68, tmp, COL_MUTED);

            if (diff >= 0) {
                fmt_time(diff, clock_str);
                clock_col = g_is_paused ? COL_PAUSE : COL_ACCENT;
            } else {
                char ot[16];
                fmt_time(-diff, ot);
                sprintf(clock_str, "+%s OT", ot);
                clock_col = COL_OVER;
            }
        } else {
            draw_str(12, 68, "MODE: STOPWATCH", COL_MUTED);
            fmt_time(g_elapsed_sec, clock_str);
            clock_col = g_is_paused ? COL_PAUSE : COL_ACCENT;
        }

        /* Main clock panel */
        vm_graphic_fill_rect(g_buf, 16, 110, SCR_W - 32, 76, COL_PANEL, COL_PANEL);
        draw_str(56, 138, clock_str, clock_col);

        /* Status line */
        if (g_is_paused) {
            char pd[16];
            fmt_time(g_pause_sec, pd);
            sprintf(tmp, "PAUSED (%s): %s", g_cur_pause_reason, pd);
            draw_str(12, 206, tmp, COL_PAUSE);
            draw_softkeys("Resume", "Stop");
        } else {
            draw_str(12, 206, "RUNNING...", COL_ACCENT);
            draw_softkeys("Pause", "Stop");
        }
    }
    else if (g_state == ST_PAUSE_MENU) {
        draw_str(12, 46, "Pause Reason:", COL_PAUSE);
        y = 80;
        for (i = 0; i < NUM_PAUSE_REASONS; i++) {
            if (i == g_menu_idx) {
                vm_graphic_fill_rect(g_buf, 12, y - 4, SCR_W - 24, 30, COL_SEL, COL_SEL);
            }
            draw_str(22, y + 3, g_pause_reasons[i], COL_TEXT);
            y += 40;
        }
        draw_softkeys("Confirm", "Resume");
    }
    else if (g_state == ST_HISTORY) {
        draw_str(12, 42, "Recent Logs (E:\\study_log.txt):", COL_MUTED);
        if (g_hist_count == 0) {
            draw_str(16, 90, "No records saved yet.", COL_TEXT);
        } else {
            y = 66;
            for (i = 0; i < g_hist_count && y < SCR_H - 36; i++) {
                draw_str(8, y, g_hist_lines[i], COL_TEXT);
                y += 22;
            }
        }
        draw_softkeys("Refresh", "Back");
    }

    vm_graphic_flush_layer(&g_layer_hdl, 1);
}

/* System lifecycle events */
static void handle_sysevt(VMINT message, VMINT param) {
    switch (message) {
        case VM_MSG_CREATE:
        case VM_MSG_ACTIVE:
            g_layer_hdl = vm_graphic_create_layer(0, 0, SCR_W, SCR_H, -1);
            vm_graphic_set_clip(0, 0, SCR_W, SCR_H);
            render();
            break;
        case VM_MSG_PAINT:
            render();
            break;
        case VM_MSG_INACTIVE:
            if (g_layer_hdl >= 0) {
                vm_graphic_delete_layer(g_layer_hdl);
                g_layer_hdl = -1;
            }
            break;
        case VM_MSG_QUIT:
            if (g_timer_id >= 0) vm_delete_timer(g_timer_id);
            if (g_layer_hdl >= 0) vm_graphic_delete_layer(g_layer_hdl);
            break;
    }
}

/* Keypad input handler */
static void handle_keyevt(VMINT event, VMINT keycode) {
    if (event != VM_KEY_EVENT_UP) return;

    if (g_state == ST_MAIN_MENU) {
        if (keycode == VM_KEY_UP && g_menu_idx > 0) g_menu_idx--;
        else if (keycode == VM_KEY_DOWN && g_menu_idx < 3) g_menu_idx++;
        else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) {
            if (g_menu_idx == 0) {
                strcpy(g_cur_cat, "Simple");
                g_state = ST_FORMAT_MENU;
                g_menu_idx = 0;
            } else if (g_menu_idx == 1) {
                g_state = ST_CATEGORY_MENU;
                g_menu_idx = 0;
            } else if (g_menu_idx == 2) {
                load_history();
                g_state = ST_HISTORY;
            } else {
                vm_exit_app();
            }
        } else if (keycode == VM_KEY_RIGHT_SOFTKEY) {
            vm_exit_app();
        }
    }
    else if (g_state == ST_CATEGORY_MENU) {
        if (keycode == VM_KEY_UP && g_menu_idx > 0) g_menu_idx--;
        else if (keycode == VM_KEY_DOWN && g_menu_idx < NUM_CATEGORIES - 1) g_menu_idx++;
        else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) {
            strcpy(g_cur_cat, g_categories[g_menu_idx]);
            g_state = ST_FORMAT_MENU;
            g_menu_idx = 0;
        } else if (keycode == VM_KEY_RIGHT_SOFTKEY) {
            g_state = ST_MAIN_MENU;
            g_menu_idx = 1;
        }
    }
    else if (g_state == ST_FORMAT_MENU) {
        if (keycode == VM_KEY_UP && g_menu_idx > 0) g_menu_idx--;
        else if (keycode == VM_KEY_DOWN && g_menu_idx < 1) g_menu_idx++;
        else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) {
            if (g_menu_idx == 0) {
                g_is_countdown = 1;
                g_state = ST_PRESET_MIN_MENU;
                g_menu_idx = 2; /* Default 20 mins */
            } else {
                g_is_countdown = 0;
                g_elapsed_sec = 0;
                g_is_paused = 0;
                g_pause_sec = 0;
                g_alerted_overtime = 0;
                g_state = ST_RUNNING;
                if (g_timer_id < 0) g_timer_id = vm_create_timer(1000, on_tick);
            }
        } else if (keycode == VM_KEY_RIGHT_SOFTKEY) {
            g_state = ST_MAIN_MENU;
            g_menu_idx = 0;
        }
    }
    else if (g_state == ST_PRESET_MIN_MENU) {
        if (keycode == VM_KEY_UP && g_menu_idx > 0) g_menu_idx--;
        else if (keycode == VM_KEY_DOWN && g_menu_idx < NUM_PRESET_MINS - 1) g_menu_idx++;
        else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) {
            g_target_sec = g_preset_mins[g_menu_idx] * 60;
            g_elapsed_sec = 0;
            g_is_paused = 0;
            g_pause_sec = 0;
            g_alerted_overtime = 0;
            g_state = ST_RUNNING;
            if (g_timer_id < 0) g_timer_id = vm_create_timer(1000, on_tick);
        } else if (keycode == VM_KEY_RIGHT_SOFTKEY) {
            g_state = ST_FORMAT_MENU;
            g_menu_idx = 0;
        }
    }
    else if (g_state == ST_RUNNING) {
        if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) {
            if (!g_is_paused) {
                g_is_paused = 1;
                g_pause_sec = 0;
                g_state = ST_PAUSE_MENU;
                g_menu_idx = 0;
            } else {
                /* Resume & log break */
                if (g_pause_sec > 0) {
                    char line[128], p_dur[16];
                    fmt_time(g_pause_sec, p_dur);
                    sprintf(line, "[Pause] %s | %s | (%s)", g_cur_pause_reason, p_dur, g_cur_cat);
                    log_to_file(line);
                }
                g_is_paused = 0;
                g_pause_sec = 0;
            }
        } else if (keycode == VM_KEY_RIGHT_SOFTKEY) {
            finish_session(g_alerted_overtime ? "Completed" : "Stopped");
        }
    }
    else if (g_state == ST_PAUSE_MENU) {
        if (keycode == VM_KEY_UP && g_menu_idx > 0) g_menu_idx--;
        else if (keycode == VM_KEY_DOWN && g_menu_idx < NUM_PAUSE_REASONS - 1) g_menu_idx++;
        else if (keycode == VM_KEY_OK || keycode == VM_KEY_LEFT_SOFTKEY) {
            strcpy(g_cur_pause_reason, g_pause_reasons[g_menu_idx]);
            g_state = ST_RUNNING;
        } else if (keycode == VM_KEY_RIGHT_SOFTKEY) {
            g_is_paused = 0;
            g_pause_sec = 0;
            g_state = ST_RUNNING;
        }
    }
    else if (g_state == ST_HISTORY) {
        if (keycode == VM_KEY_LEFT_SOFTKEY || keycode == VM_KEY_OK) {
            load_history();
        } else if (keycode == VM_KEY_RIGHT_SOFTKEY) {
            g_state = ST_MAIN_MENU;
            g_menu_idx = 2;
        }
    }

    render();
}
