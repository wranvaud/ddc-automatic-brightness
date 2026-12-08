/*
 * DDC Automatic Brightness - C/GTK Implementation
 * A GUI application for automatic monitor brightness control using DDC/CI
 * 
 * Based on ddccontrol project patterns
 */

#include <gtk/gtk.h>
#include <glib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <sys/file.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <dirent.h>
#include <glib-unix.h>

#if HAVE_SYSTEMD
#include <systemd/sd-login.h>
#endif

/* Check if libudev is available - this will be defined by the Makefile */
#ifdef HAVE_LIBUDEV
    #include <libudev.h>
#endif

#ifdef HAVE_LIBAYATANA_APPINDICATOR
#include <libayatana-appindicator/app-indicator.h>
#define HAVE_APPINDICATOR 1
#elif defined(HAVE_LIBAPPINDICATOR)
#include <libappindicator/app-indicator.h>
#define HAVE_APPINDICATOR 1
#else
#define HAVE_APPINDICATOR 0
#endif

#include "brightness_control.h"
#include "monitor_detect.h"
#include "config.h"
#include "scheduler.h"
#include "light_sensor.h"
#include "laptop_backlight.h"
#include "light_sensor_dialog.h"
#include "power_management.h"

/* Application version information */
#define APP_VERSION "1.1.3"
#define APP_NAME "DDC Automatic Brightness"
#define APP_AUTHOR "Drilix LTDA"

/* BUILD_DATE is injected by the Makefile at compile time (date the object
 * files were actually built). Fall back to "unknown" if compiled another way. */
#ifndef BUILD_DATE
#define BUILD_DATE "unknown"
#endif

/* Timer and delay constants */
#define AUTO_BRIGHTNESS_INTERVAL_SECONDS 5
/* The Samsung U32J59x's DDC/CI firmware stops answering until power-cycled
 * (2026-11-27, 12-02, 12-07 twice). On 2026-12-07 it hung after 31 automatic
 * writes in 26 min, mostly 1-2% light-sensor wobbles sent 1-1.5 s apart. So
 * automatic changes now jump straight to the target in one write, skip changes
 * smaller than the deadband, and leave at least MIN_AUTO_WRITE_INTERVAL between
 * writes. Manual changes (slider, tray) are written directly and not affected. */
#define BRIGHTNESS_TRANSITION_INTERVAL_MS 1000
#define BRIGHTNESS_TRANSITION_MAX_STEP 100
#define AUTO_BRIGHTNESS_DEADBAND 3            /* % */
#define MIN_AUTO_WRITE_INTERVAL_SECONDS 15
#define SLIDER_WRITE_DELAY_MS 400        /* Write only the slider's last value once dragging pauses */
#define MONITOR_RETRY_INITIAL_SECONDS 30
#define MONITOR_REFRESH_RATE_LIMIT_SECONDS 1
#define UDEV_DEBOUNCE_ADD_SECONDS 5      /* Longer delay for device addition to allow DDC/CI to stabilize */
#define UDEV_DEBOUNCE_REMOVE_SECONDS 2   /* Shorter delay for device removal */
#define DDC_COOLDOWN_SECONDS 60          /* Pause all DDC after repeated failures to let DP link recover */

/* Global application state */
typedef struct {
    GtkWidget *main_window;
    GtkWidget *monitor_combo;
    GtkWidget *brightness_scale;
    GtkWidget *brightness_label;
    GtkWidget *auto_brightness_disabled_radio;
    GtkWidget *auto_brightness_schedule_radio;
    GtkWidget *auto_brightness_sensor_radio;
    GtkWidget *auto_brightness_laptop_radio;
    GtkWidget *schedule_button;
    GtkWidget *curve_button;
    GtkWidget *brightness_offset_scale;
    GtkWidget *brightness_offset_label;
    GtkWidget *start_minimized_check;
    GtkWidget *show_brightness_tray_check;
    GtkWidget *show_light_level_tray_check;

    MonitorList *monitors;
    Monitor *current_monitor;
    AppConfig *config;
    BrightnessScheduler *scheduler;
    LightSensor *light_sensor;
    LaptopBacklight *laptop_backlight;

    gboolean updating_from_auto;
    gboolean in_monitor_refresh;
    guint auto_brightness_timer;
    guint brightness_transition_timer;
    gboolean start_minimized;

    /* Laptop backlight inotify monitoring */
    int laptop_backlight_inotify_fd;
    int laptop_backlight_watch_fd;
    GIOChannel *laptop_backlight_io_channel;
    guint laptop_backlight_watch_id;
    int last_laptop_brightness;

    /* Monitor detection retry state */
    guint monitor_retry_timer;
    guint recheck_timer_id;
    int monitor_retry_attempt;
    gboolean monitors_found;

    /* Pending slider write (debounced so a drag doesn't send one write per pixel) */
    guint slider_write_timer;
    /* DDC error cooldown: timestamp until which all DDC commands are paused */
    time_t ddc_cooldown_until;

    /* Pending debounced write of the config file */
    guint config_save_timer;

    /* TRUE while another session (e.g. another account) owns the screen */
    gboolean session_was_inactive;

    /* Last seen "connector=status;" list, to spot monitors plugged in directly */
    char *drm_connector_state;
    
    /* Udev monitoring for hardware changes */
#if HAVE_LIBUDEV
    struct udev *udev;
    struct udev_monitor *udev_monitor;
    GIOChannel *udev_io_channel;
    guint udev_watch_id;
#endif
    
    /* Power management for suspend/resume handling */
    PowerManager *power_manager;
    
#if HAVE_APPINDICATOR
    AppIndicator *indicator;
    GtkWidget *indicator_menu;
#endif
} AppData;

static AppData app_data = {0};

/* Write settings to disk shortly after a change. Settings used to be written only
 * on a clean exit, which never happens at logout or shutdown, so changes were lost. */
static gboolean config_save_timer_callback(gpointer data)
{
    (void)data;
    app_data.config_save_timer = 0;
    if (app_data.config) {
        config_save(app_data.config);
    }
    return G_SOURCE_REMOVE;
}

static void request_config_save(void)
{
    if (!app_data.config || app_data.config_save_timer) {
        return;
    }
    app_data.config_save_timer = g_timeout_add_seconds(1, config_save_timer_callback, NULL);
}

/* SIGTERM/SIGINT/SIGHUP: leave the main loop so the normal cleanup (and save) runs */
static gboolean on_quit_signal(gpointer data)
{
    g_message("Received %s, saving settings and exiting", (const char *)data);
    gtk_main_quit();
    return G_SOURCE_REMOVE;
}

/* TRUE when this account's session is the one on screen. Every account that is
 * logged in runs its own copy of the app, and they all reach the same monitors,
 * so only the copy in the foreground session may touch DDC. */
static gboolean session_is_active(void)
{
#if HAVE_SYSTEMD
    char *session = NULL;
    uid_t uid = 0;
    int r = sd_seat_get_active("seat0", &session, &uid);
    free(session);
    if (r < 0) {
        return TRUE;  /* No seat information: don't block this copy */
    }
    return uid == getuid();
#else
    return TRUE;
#endif
}

/* g_ptr_array_sort() passes pointers to the elements */
static gint compare_str_ptrs(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(*(const char * const *)a, *(const char * const *)b);
}

/* Snapshot of every DRM connector's status, e.g. "card1-DP-1=connected;..." */
static char* read_drm_connector_state(void)
{
    GString *state = g_string_new(NULL);
    DIR *dir = opendir("/sys/class/drm");
    if (dir) {
        GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (g_str_has_prefix(entry->d_name, "card") && strchr(entry->d_name, '-')) {
                g_ptr_array_add(names, g_strdup(entry->d_name));
            }
        }
        closedir(dir);
        g_ptr_array_sort(names, compare_str_ptrs);
        for (guint i = 0; i < names->len; i++) {
            const char *name = g_ptr_array_index(names, i);
            char *path = g_strdup_printf("/sys/class/drm/%s/status", name);
            char *status = NULL;
            if (g_file_get_contents(path, &status, NULL, NULL)) {
                g_strstrip(status);
                g_string_append_printf(state, "%s=%s;", name, status);
                g_free(status);
            }
            g_free(path);
        }
        g_ptr_array_free(names, TRUE);
    }
    return g_string_free(state, FALSE);
}

/* Forward declarations */
static void on_window_destroy(GtkWidget *widget, gpointer data);
static void on_monitor_changed(GtkComboBox *combo, gpointer data);
static void on_brightness_changed(GtkRange *range, gpointer data);
static void on_auto_brightness_mode_changed(GtkToggleButton *button, gpointer data);
static void on_brightness_offset_changed(GtkRange *range, gpointer data);
static void on_schedule_clicked(GtkButton *button, gpointer data);
static void on_curve_clicked(GtkButton *button, gpointer data);
static void on_refresh_monitors_clicked(GtkButton *button, gpointer data);
static void on_about_clicked(GtkButton *button, gpointer data);
static void load_light_sensor_curve_for_monitor(const char *device_path, const char *reason);
static void on_start_minimized_toggled(GtkToggleButton *button, gpointer data);
static void on_show_brightness_tray_toggled(GtkToggleButton *button, gpointer data);
static void on_show_light_level_tray_toggled(GtkToggleButton *button, gpointer data);
static gboolean auto_brightness_timer_callback(gpointer data);
static gboolean brightness_transition_timer_callback(gpointer data);
static gboolean setup_laptop_backlight_monitoring(void);
static void cleanup_laptop_backlight_monitoring(void);
static gboolean on_laptop_backlight_change(GIOChannel *channel, GIOCondition condition, gpointer data);
static void setup_ui(void);
static gboolean monitor_is_controllable(Monitor *monitor);
static MonitorList* filter_controllable_monitors(MonitorList *all_monitors);
static void load_monitors(void);
static gboolean load_monitors_with_retry(gpointer data);
static gboolean recheck_monitors_immediately(gpointer data);
static gboolean auto_refresh_monitors_on_failure(void);
static void update_brightness_display(void);
static gboolean on_window_delete_event(GtkWidget *widget, GdkEvent *event, gpointer data);
#if HAVE_LIBUDEV
static gboolean setup_udev_monitoring(void);
static void cleanup_udev_monitoring(void);
static gboolean on_udev_event(GIOChannel *channel, GIOCondition condition, gpointer data);
#endif
static void on_suspend_prepare(gpointer data);
static void on_resume_complete(gpointer data);

/* Deferred mode change callback declaration (used by both windowed and tray modes) */
static gboolean deferred_mode_change_callback(gpointer user_data);

#if HAVE_APPINDICATOR
static void setup_tray_indicator(void);
static void on_indicator_brightness_20(GtkMenuItem *item, gpointer data);
static void on_indicator_brightness_25(GtkMenuItem *item, gpointer data);
static void on_indicator_brightness_35(GtkMenuItem *item, gpointer data);
static void on_indicator_brightness_50(GtkMenuItem *item, gpointer data);
static void on_indicator_brightness_70(GtkMenuItem *item, gpointer data);
static void on_indicator_brightness_100(GtkMenuItem *item, gpointer data);
static void on_indicator_auto_schedule(GtkMenuItem *item, gpointer data);
static void on_indicator_auto_sensor(GtkMenuItem *item, gpointer data);
static void on_indicator_auto_main_display(GtkMenuItem *item, gpointer data);
static void on_indicator_show_window(GtkMenuItem *item, gpointer data);
static void on_indicator_quit(GtkMenuItem *item, gpointer data);
static void update_indicator_menu(void);
static void on_indicator_menu_show(GtkWidget *menu, gpointer data);
static void update_tray_icon_label(void);
#endif

/* Single-instance guard: an flock() held on a lock file in the runtime dir.
 * Prevents two instances polling DDC/CI concurrently, which can hammer a
 * flaky external monitor's AUX channel hard enough to wedge it (see the DDC
 * failure backoff in brightness_control.c). The fd is intentionally leaked
 * for the lifetime of the process so the lock is held until it exits or
 * crashes, at which point the kernel releases it automatically. */
static gboolean acquire_single_instance_lock(void)
{
    const char *runtime_dir = g_get_user_runtime_dir();
    char *lock_path = g_build_filename(runtime_dir, "ddc-automatic-brightness-gtk.lock", NULL);

    int fd = open(lock_path, O_CREAT | O_RDWR, 0600);
    g_free(lock_path);

    if (fd < 0) {
        g_warning("Could not open single-instance lock file: %s", g_strerror(errno));
        return TRUE; /* fail open rather than block startup over a lock file issue */
    }

    if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
        if (errno == EWOULDBLOCK) {
            close(fd);
            return FALSE; /* another instance already holds the lock */
        }
        g_warning("Could not acquire single-instance lock: %s", g_strerror(errno));
        close(fd);
        return TRUE; /* fail open */
    }

    return TRUE;
}

/* Main entry point */
int main(int argc, char *argv[])
{
    if (!acquire_single_instance_lock()) {
        fprintf(stderr, "DDC Automatic Brightness is already running.\n");
        return 1;
    }

    gboolean start_minimized = FALSE;
    gboolean no_gui = FALSE;
    
    /* Parse command line arguments */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--tray") == 0 || strcmp(argv[i], "--minimized") == 0) {
            start_minimized = TRUE;
        } else if (strcmp(argv[i], "--no-gui") == 0) {
            no_gui = TRUE;
            start_minimized = TRUE;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("DDC Automatic Brightness (GTK version)\n");
            printf("Usage: %s [options]\n", argv[0]);
            printf("Options:\n");
            printf("  --tray, --minimized  Start minimized to system tray\n");
            printf("  --no-gui             Run in background (tray only)\n");
            printf("  --help, -h           Show this help\n");
            return 0;
        }
    }
    
    /* Initialize GTK */
    gtk_init(&argc, &argv);

    g_unix_signal_add(SIGTERM, on_quit_signal, (gpointer)"SIGTERM");
    g_unix_signal_add(SIGINT, on_quit_signal, (gpointer)"SIGINT");
    g_unix_signal_add(SIGHUP, on_quit_signal, (gpointer)"SIGHUP");
    
    /* Initialize application components */
    app_data.config = config_new();
    if (!config_load(app_data.config)) {
        g_warning("Failed to load configuration, using defaults");
    }

    int pruned = config_prune_stale_monitors(app_data.config);
    if (pruned > 0) {
        g_message("Pruned %d stale monitor(s) from configuration", pruned);
    }

    app_data.scheduler = scheduler_new();
    if (!scheduler_load_from_config(app_data.scheduler, app_data.config)) {
        /* Load default schedule */
        scheduler_add_time(app_data.scheduler, 9, 0, 70);   /* 9:00 AM - 70% */
        scheduler_add_time(app_data.scheduler, 11, 0, 80);  /* 11:00 AM - 80% */
        scheduler_add_time(app_data.scheduler, 13, 0, 90);  /* 1:00 PM - 90% */
        scheduler_add_time(app_data.scheduler, 15, 0, 85);  /* 3:00 PM - 85% */
        scheduler_add_time(app_data.scheduler, 17, 0, 70);  /* 5:00 PM - 70% */
        scheduler_add_time(app_data.scheduler, 19, 0, 50);  /* 7:00 PM - 50% */
    }

    /* Initialize light sensor */
    app_data.light_sensor = light_sensor_new();
    if (light_sensor_is_available(app_data.light_sensor)) {
        g_message("Ambient light sensor available for automatic brightness control");
    }

    /* Initialize laptop backlight */
    app_data.laptop_backlight = laptop_backlight_new();
    if (laptop_backlight_is_available(app_data.laptop_backlight)) {
        g_message("Laptop backlight available for automatic brightness control");
    }
    
    /* Initialize power manager for suspend/resume handling */
    app_data.power_manager = power_manager_new();
    power_manager_set_callbacks(app_data.power_manager,
                                 on_suspend_prepare,
                                 on_resume_complete,
                                 NULL);
    if (power_manager_setup_monitoring(app_data.power_manager)) {
        g_message("Suspend/resume monitoring enabled");
    } else {
        g_message("Suspend/resume monitoring not available");
    }
    
    /* Check configuration for start minimized */
    if (!start_minimized) {
        start_minimized = config_get_start_minimized(app_data.config);
    }
    app_data.start_minimized = start_minimized;
    
    /* Setup UI */
    setup_ui();
    
    /* Setup tray indicator */
#if HAVE_APPINDICATOR
    setup_tray_indicator();
#endif
    
    /* Setup udev monitoring for hardware changes */
#if HAVE_LIBUDEV
    setup_udev_monitoring();
#endif

    /* Setup laptop backlight monitoring for real-time brightness changes */
    setup_laptop_backlight_monitoring();

    /* Load monitors */
    load_monitors();
    
    /* Update tray icon after initial monitor detection */
#if HAVE_APPINDICATOR
    update_tray_icon_label();
#endif
    
    /* Start timer for menu updates and auto brightness (runs always) */
    app_data.auto_brightness_timer = g_timeout_add_seconds(AUTO_BRIGHTNESS_INTERVAL_SECONDS,
                                                          auto_brightness_timer_callback,
                                                          &app_data);

    /* Start timer for gradual brightness transitions (runs every 0.2 seconds for smooth 1% steps) */
    app_data.brightness_transition_timer = g_timeout_add(BRIGHTNESS_TRANSITION_INTERVAL_MS,
                                                         brightness_transition_timer_callback,
                                                         &app_data);

    /* Show main window unless starting minimized */
    if (!start_minimized || !HAVE_APPINDICATOR) {
        gtk_widget_show_all(app_data.main_window);
    } else {
        /* Hide window if starting minimized and tray is available */
        /* Window will be shown when needed */
    }
    
    /* Start GTK main loop */
    gtk_main();
    
    /* Cleanup */
    if (app_data.auto_brightness_timer > 0) {
        g_source_remove(app_data.auto_brightness_timer);
    }

    if (app_data.brightness_transition_timer > 0) {
        g_source_remove(app_data.brightness_transition_timer);
    }

    if (app_data.monitor_retry_timer > 0) {
        g_source_remove(app_data.monitor_retry_timer);
    }
    
    /* Cleanup udev monitoring */
#if HAVE_LIBUDEV
    cleanup_udev_monitoring();
#endif

    /* Cleanup laptop backlight monitoring */
    cleanup_laptop_backlight_monitoring();

    if (app_data.monitors) {
        monitor_list_free(app_data.monitors);
    }

    if (app_data.scheduler) {
        scheduler_free(app_data.scheduler);
    }

    if (app_data.light_sensor) {
        light_sensor_free(app_data.light_sensor);
    }

    if (app_data.laptop_backlight) {
        laptop_backlight_free(app_data.laptop_backlight);
    }

    /* Cleanup power manager */
    if (app_data.power_manager) {
        power_manager_free(app_data.power_manager);
    }

    if (app_data.config_save_timer > 0) {
        g_source_remove(app_data.config_save_timer);
        app_data.config_save_timer = 0;
    }

    g_free(app_data.drm_connector_state);

    if (app_data.config) {
        config_save(app_data.config);
        config_free(app_data.config);
    }

    return 0;
}

/* Window destroy callback */
static void on_window_destroy(GtkWidget *widget, gpointer data)
{
    gtk_main_quit();
}

/* Monitor selection changed */
static void on_monitor_changed(GtkComboBox *combo, gpointer data)
{
    (void)data;

    /* Skip if we're in the middle of a monitor refresh to avoid recursion */
    if (app_data.in_monitor_refresh) {
        g_message("Skipping on_monitor_changed during refresh");
        return;
    }

    gint active = gtk_combo_box_get_active(combo);
    if (active >= 0 && app_data.monitors) {
        app_data.current_monitor = monitor_list_get_monitor(app_data.monitors, active);

        if (app_data.current_monitor) {
            /* Save as default monitor */
            config_set_default_monitor(app_data.config,
                                     monitor_get_config_key(app_data.current_monitor));
            request_config_save();

            /* Read current brightness */
            int brightness = monitor_get_brightness_with_retry(app_data.current_monitor, auto_refresh_monitors_on_failure);

            /* If refresh was triggered, app_data.current_monitor has been updated to the new monitor.
             * Retry reading brightness from the refreshed monitor. */
            if (brightness < 0 && app_data.current_monitor) {
                g_message("Retrying brightness read after auto-refresh...");
                brightness = monitor_get_brightness(app_data.current_monitor);
                if (brightness >= 0) {
                    g_message("Brightness read successful on retry: %d%%", brightness);
                } else {
                    g_message("Brightness read still failed after retry");
                }
            }

            if (brightness >= 0) {
                app_data.updating_from_auto = TRUE;
                gtk_range_set_value(GTK_RANGE(app_data.brightness_scale), brightness);
                app_data.updating_from_auto = FALSE;
                update_brightness_display();
            }
            
            /* Load auto brightness mode for this monitor */
            AutoBrightnessMode mode = config_get_monitor_auto_brightness_mode(app_data.config,
                                                                              monitor_get_config_key(app_data.current_monitor));

            /* Block radio button signals to prevent cascading callbacks during monitor refresh */
            g_signal_handlers_block_by_func(app_data.auto_brightness_disabled_radio,
                                           G_CALLBACK(on_auto_brightness_mode_changed), NULL);
            g_signal_handlers_block_by_func(app_data.auto_brightness_schedule_radio,
                                           G_CALLBACK(on_auto_brightness_mode_changed), NULL);
            g_signal_handlers_block_by_func(app_data.auto_brightness_sensor_radio,
                                           G_CALLBACK(on_auto_brightness_mode_changed), NULL);
            g_signal_handlers_block_by_func(app_data.auto_brightness_laptop_radio,
                                           G_CALLBACK(on_auto_brightness_mode_changed), NULL);

            /* Update radio buttons based on mode */
            switch (mode) {
                case AUTO_BRIGHTNESS_MODE_DISABLED:
                    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_disabled_radio), TRUE);
                    break;
                case AUTO_BRIGHTNESS_MODE_TIME_SCHEDULE:
                    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_schedule_radio), TRUE);
                    break;
                case AUTO_BRIGHTNESS_MODE_LIGHT_SENSOR:
                    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_sensor_radio), TRUE);
                    break;
                case AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY:
                    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_laptop_radio), TRUE);
                    break;
            }

            /* Unblock radio button signals */
            g_signal_handlers_unblock_by_func(app_data.auto_brightness_disabled_radio,
                                             G_CALLBACK(on_auto_brightness_mode_changed), NULL);
            g_signal_handlers_unblock_by_func(app_data.auto_brightness_schedule_radio,
                                             G_CALLBACK(on_auto_brightness_mode_changed), NULL);
            g_signal_handlers_unblock_by_func(app_data.auto_brightness_sensor_radio,
                                             G_CALLBACK(on_auto_brightness_mode_changed), NULL);
            g_signal_handlers_unblock_by_func(app_data.auto_brightness_laptop_radio,
                                             G_CALLBACK(on_auto_brightness_mode_changed), NULL);

            /* Load brightness offset for this monitor */
            int offset = config_get_monitor_brightness_offset(app_data.config,
                                                             monitor_get_config_key(app_data.current_monitor));
            app_data.updating_from_auto = TRUE;
            gtk_range_set_value(GTK_RANGE(app_data.brightness_offset_scale), offset);
            app_data.updating_from_auto = FALSE;

            /* Update offset label */
            char offset_text[16];
            if (offset >= 0) {
                snprintf(offset_text, sizeof(offset_text), "+%d%%", offset);
            } else {
                snprintf(offset_text, sizeof(offset_text), "%d%%", offset);
            }
            gtk_label_set_text(GTK_LABEL(app_data.brightness_offset_label), offset_text);

            /* Load light sensor curve for this monitor (only when monitor changes) */
            if (light_sensor_is_available(app_data.light_sensor)) {
                load_light_sensor_curve_for_monitor(monitor_get_config_key(app_data.current_monitor), "monitor changed");
            }
        }
    }
}

/* Brightness slider changed */
static gboolean slider_write_timer_callback(gpointer data)
{
    (void)data;
    app_data.slider_write_timer = 0;
    if (app_data.current_monitor) {
        int brightness = (int)gtk_range_get_value(GTK_RANGE(app_data.brightness_scale));
        monitor_set_brightness_with_retry(app_data.current_monitor, brightness, auto_refresh_monitors_on_failure);
        update_brightness_display();
    }
    return G_SOURCE_REMOVE;
}

static void on_brightness_changed(GtkRange *range, gpointer data)
{
    (void)range;
    if (app_data.updating_from_auto) {
        return;
    }

    if (app_data.current_monitor) {
        /* Debounce: a drag fires this for every value; write only the last one */
        if (app_data.slider_write_timer > 0) {
            g_source_remove(app_data.slider_write_timer);
        }
        app_data.slider_write_timer = g_timeout_add(SLIDER_WRITE_DELAY_MS, slider_write_timer_callback, NULL);
        monitor_set_target_brightness(app_data.current_monitor, -1);

        /* Disable auto brightness when user manually adjusts */
        if (!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_disabled_radio))) {
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_disabled_radio), TRUE);
        }
    }
}

/* Brightness offset slider changed */
static void on_brightness_offset_changed(GtkRange *range, gpointer data)
{
    (void)data;

    if (app_data.updating_from_auto) {
        return;
    }

    if (!app_data.current_monitor) {
        return;
    }

    int offset = (int)gtk_range_get_value(range);

    /* Update label */
    char text[16];
    if (offset >= 0) {
        snprintf(text, sizeof(text), "+%d%%", offset);
    } else {
        snprintf(text, sizeof(text), "%d%%", offset);
    }
    gtk_label_set_text(GTK_LABEL(app_data.brightness_offset_label), text);

    /* Save offset for this monitor */
    config_set_monitor_brightness_offset(app_data.config,
                                         monitor_get_config_key(app_data.current_monitor),
                                         offset);
    config_save(app_data.config);
}

/* Load the light sensor curve for a specific monitor from config */
static void load_light_sensor_curve_for_monitor(const char *device_path, const char *reason)
{
    if (!device_path || !app_data.light_sensor) {
        return;
    }

    /* Skip configuration reload during monitor refresh to prevent feedback loops */
    if (app_data.in_monitor_refresh) {
        g_debug("Skipping curve load during monitor refresh for %s (reason: %s)", device_path, reason);
        return;
    }

    /* Load curve from config */
    LightSensorCurvePoint *points = NULL;
    int count = 0;

    if (config_load_light_sensor_curve(app_data.config, device_path, &points, &count)) {
        /* Successfully loaded curve from config */
        g_message("Loaded %d curve points for monitor %s [%s]", count, device_path, reason);

        /* Apply the curve to the light sensor */
        if (count >= 2) {
            /* Use the new flexible API that accepts any number of points */
            light_sensor_set_curve(app_data.light_sensor, points, count);
        }

        g_free(points);
    } else {
        /* No curve configured, use default */
        g_message("No curve configured for monitor %s, using defaults", device_path);
        /* The light sensor already has default values, so nothing to do */
    }
}

/* Auto brightness mode radio button changed */
static void on_auto_brightness_mode_changed(GtkToggleButton *button, gpointer data)
{
    if (!gtk_toggle_button_get_active(button)) {
        /* Ignore deactivation signals, only handle activation */
        return;
    }

    if (!app_data.current_monitor) {
        return;
    }

    /* Determine which mode was selected */
    AutoBrightnessMode mode = AUTO_BRIGHTNESS_MODE_DISABLED;

    if (button == GTK_TOGGLE_BUTTON(app_data.auto_brightness_disabled_radio)) {
        mode = AUTO_BRIGHTNESS_MODE_DISABLED;
    } else if (button == GTK_TOGGLE_BUTTON(app_data.auto_brightness_schedule_radio)) {
        mode = AUTO_BRIGHTNESS_MODE_TIME_SCHEDULE;
    } else if (button == GTK_TOGGLE_BUTTON(app_data.auto_brightness_sensor_radio)) {
        mode = AUTO_BRIGHTNESS_MODE_LIGHT_SENSOR;
    } else if (button == GTK_TOGGLE_BUTTON(app_data.auto_brightness_laptop_radio)) {
        mode = AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY;
    }

    /* Save setting per monitor (fast, in-memory only) */
    config_set_monitor_auto_brightness_mode(app_data.config,
                                            monitor_get_config_key(app_data.current_monitor),
                                            mode);
    request_config_save();

    /* Schedule high-priority callback for I/O operations (runs within ~1ms) */
    g_timeout_add(1, deferred_mode_change_callback, GINT_TO_POINTER(mode));
}

/* Schedule configuration button clicked */
static void on_schedule_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    (void)data;
    /* This will open a schedule configuration dialog */
    /* Implementation in separate file for clarity */
    show_schedule_dialog(app_data.main_window, app_data.scheduler, app_data.config);
}

/* Curve configuration button clicked */
static void on_curve_clicked(GtkButton *button, gpointer data)
{
    (void)button;
    (void)data;

    if (!app_data.current_monitor) {
        return;
    }

    const char *device_path = monitor_get_config_key(app_data.current_monitor);
    const char *display_name = monitor_get_display_name(app_data.current_monitor);

    /* Open curve configuration dialog */
    show_light_sensor_dialog(app_data.main_window, app_data.config, device_path, display_name);

    /* Reload the curve after dialog closes (user may have saved changes) */
    if (light_sensor_is_available(app_data.light_sensor)) {
        load_light_sensor_curve_for_monitor(device_path, "curve dialog closed");
    }
}

/* Refresh monitors button clicked */
static void on_refresh_monitors_clicked(GtkButton *button, gpointer data)
{
    /* Cancel any pending retry timer */
    if (app_data.monitor_retry_timer > 0) {
        g_source_remove(app_data.monitor_retry_timer);
        app_data.monitor_retry_timer = 0;
    }
    
    /* Set retry attempt to a manual value to show error dialog if no monitors found */
    app_data.monitor_retry_attempt = -2;  /* Special value for manual refresh */
    load_monitors();
    app_data.monitor_retry_attempt = 0;   /* Reset after manual refresh */
}

/* About button callback - shows application information */
static void on_about_clicked(GtkButton *button, gpointer data)
{
    (void)button; (void)data;

    /* Create a plain dialog (silent, no sound) */
    GtkWidget *about_dialog = gtk_dialog_new_with_buttons(
        "About",
        GTK_WINDOW(app_data.main_window),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "OK",
        GTK_RESPONSE_OK,
        NULL);

    /* Get content area */
    GtkWidget *content_area = gtk_dialog_get_content_area(GTK_DIALOG(about_dialog));
    gtk_container_set_border_width(GTK_CONTAINER(content_area), 20);

    /* Create vertical box for content */
    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_add(GTK_CONTAINER(content_area), vbox);

    /* App name and version */
    char *title_text = g_strdup_printf("<span size='large' weight='bold'>%s v%s</span>", APP_NAME, APP_VERSION);
    GtkWidget *title_label = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(title_label), title_text);
    gtk_box_pack_start(GTK_BOX(vbox), title_label, FALSE, FALSE, 5);
    g_free(title_text);

    /* Description */
    GtkWidget *desc_label = gtk_label_new("A GUI application for automatic monitor brightness\ncontrol using DDC/CI");
    gtk_label_set_justify(GTK_LABEL(desc_label), GTK_JUSTIFY_CENTER);
    gtk_box_pack_start(GTK_BOX(vbox), desc_label, FALSE, FALSE, 5);

    /* Separator */
    GtkWidget *separator1 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_box_pack_start(GTK_BOX(vbox), separator1, FALSE, FALSE, 5);

    /* Build date */
    GtkWidget *date_title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(date_title), "<b>Build Date</b>");
    gtk_box_pack_start(GTK_BOX(vbox), date_title, FALSE, FALSE, 0);

    GtkWidget *date_value = gtk_label_new(BUILD_DATE);
    gtk_box_pack_start(GTK_BOX(vbox), date_value, FALSE, FALSE, 5);

    /* Author */
    GtkWidget *author_title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(author_title), "<b>Author</b>");
    gtk_box_pack_start(GTK_BOX(vbox), author_title, FALSE, FALSE, 0);

    GtkWidget *author_value = gtk_label_new(APP_AUTHOR);
    gtk_box_pack_start(GTK_BOX(vbox), author_value, FALSE, FALSE, 5);

    /* Repository link */
    GtkWidget *repo_title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(repo_title), "<b>Repository</b>");
    gtk_box_pack_start(GTK_BOX(vbox), repo_title, FALSE, FALSE, 0);

    GtkWidget *repo_value = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(repo_value), "<a href=\"https://github.com/wranvaud/ddc-automatic-brightness\">https://github.com/wranvaud/ddc-automatic-brightness</a>");
    gtk_label_set_line_wrap(GTK_LABEL(repo_value), TRUE);
    gtk_label_set_selectable(GTK_LABEL(repo_value), TRUE);
    gtk_box_pack_start(GTK_BOX(vbox), repo_value, FALSE, FALSE, 5);

    /* Separator */
    GtkWidget *separator2 = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_box_pack_start(GTK_BOX(vbox), separator2, FALSE, FALSE, 5);

    /* License */
    GtkWidget *license_title = gtk_label_new(NULL);
    gtk_label_set_markup(GTK_LABEL(license_title), "<b>License</b>");
    gtk_box_pack_start(GTK_BOX(vbox), license_title, FALSE, FALSE, 0);

    GtkWidget *license_value = gtk_label_new("GNU General Public License v2.0");
    gtk_box_pack_start(GTK_BOX(vbox), license_value, FALSE, FALSE, 15);

    gtk_widget_show_all(content_area);
    gtk_dialog_run(GTK_DIALOG(about_dialog));
    gtk_widget_destroy(about_dialog);
}

/* Brightness transition timer callback - handles gradual brightness changes */
static gboolean brightness_transition_timer_callback(gpointer data)
{
    (void)data;  /* Unused parameter */

    /* Skip all DDC commands while screen is blanked, suspended, or in cooldown */
    if (app_data.power_manager &&
        (power_manager_is_screen_blanked(app_data.power_manager) ||
         power_manager_is_system_suspended(app_data.power_manager))) {
        return TRUE;
    }

    if (time(NULL) < app_data.ddc_cooldown_until) {
        return TRUE;
    }

    if (app_data.session_was_inactive || !session_is_active()) {
        return TRUE;
    }

    /* Process each monitor's transition */
    if (app_data.monitors) {
        for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
            Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
            int current = monitor_get_current_brightness(monitor);
            int target = monitor_get_target_brightness(monitor);

            /* Skip if no transition needed */
            if (target < 0 || current == target) {
                continue;
            }

            /* Skip monitors currently backing off after repeated DDC failures —
             * stepping into an already-failing channel on every tick is what turns
             * a transient DDC/AUX glitch into a sustained storm that can collapse
             * the physical DP link. */
            if (monitor_is_ddc_backoff_active(monitor)) {
                continue;
            }

            /* Ignore small automatic changes (light sensor noise) */
            if (current >= 0 && abs(target - current) < AUTO_BRIGHTNESS_DEADBAND) {
                monitor_set_target_brightness(monitor, -1);
                continue;
            }

            /* Rate limit automatic writes; the latest target is written when due */
            static gint64 last_auto_write_us = 0;
            gint64 now_us = g_get_monotonic_time();
            if (last_auto_write_us > 0 &&
                now_us - last_auto_write_us < (gint64)MIN_AUTO_WRITE_INTERVAL_SECONDS * G_USEC_PER_SEC) {
                continue;
            }
            last_auto_write_us = now_us;

            /* Move one step (up to BRIGHTNESS_TRANSITION_MAX_STEP) toward target */
            int next_brightness;
            if (current < 0) {
                /* Unknown current brightness, jump directly to target */
                next_brightness = target;
            } else if (current < target) {
                next_brightness = MIN(current + BRIGHTNESS_TRANSITION_MAX_STEP, target);
            } else {
                next_brightness = MAX(current - BRIGHTNESS_TRANSITION_MAX_STEP, target);
            }
            g_message("Transition step on %s: %d%% -> %d%% (target %d%%)",
                      monitor_get_device_path(monitor), current, next_brightness, target);

            /* Set the brightness */
            monitor_set_brightness_with_retry(monitor, next_brightness, auto_refresh_monitors_on_failure);

            /* Update UI if this is the current monitor */
            if (monitor == app_data.current_monitor) {
                app_data.updating_from_auto = TRUE;
                gtk_range_set_value(GTK_RANGE(app_data.brightness_scale), next_brightness);
                app_data.updating_from_auto = FALSE;
                /* Update the label below the slider to reflect current brightness */
                update_brightness_display();
            }

            /* If we've reached the target, clear it */
            if (next_brightness == target) {
                monitor_set_target_brightness(monitor, -1);
            }
        }
    }

    /* Note: Tray icon and menu are already updated by update_brightness_display()
     * when processing the current monitor above */

    /* Continue timer */
    return TRUE;
}

/* Auto brightness timer callback */
static gboolean auto_brightness_timer_callback(gpointer data)
{
    static gboolean previously_blanked = FALSE;

    /* Pause while another account's session is on screen; when ours comes back,
     * re-detect monitors since they may have been changed in the meantime. */
    if (!session_is_active()) {
        if (!app_data.session_was_inactive) {
            g_message("Session is no longer in the foreground, pausing monitor control");
            app_data.session_was_inactive = TRUE;
        }
        return TRUE;
    }
    if (app_data.session_was_inactive) {
        app_data.session_was_inactive = FALSE;
        g_message("Session is back in the foreground, re-detecting monitors");
        if (app_data.recheck_timer_id > 0) {
            g_source_remove(app_data.recheck_timer_id);
        }
        app_data.recheck_timer_id = g_timeout_add_seconds(1, recheck_monitors_immediately, NULL);
        return TRUE;
    }

    if (!app_data.current_monitor) {
        return TRUE;
    }

    /* Don't touch DDC while the screen is blanked or system is suspended */
    if (app_data.power_manager &&
        (power_manager_is_screen_blanked(app_data.power_manager) ||
         power_manager_is_system_suspended(app_data.power_manager))) {
        previously_blanked = TRUE;
        return TRUE;
    }

    /* First tick after screen unblanks: reset stable_lux on all monitors so the
     * light-sensor mode recalculates and pushes the correct brightness immediately. */
    if (previously_blanked && app_data.monitors) {
        g_message("Screen unblanked — resetting brightness state for all monitors");
        for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
            monitor_set_stable_lux(monitor_list_get_monitor(app_data.monitors, i), -1.0);
        }
        previously_blanked = FALSE;
    }

    /* Process each monitor based on its auto brightness mode */
    /* Note: app_data.monitors only contains controllable monitors (filtered during detection) */
    if (app_data.monitors) {
        for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
            Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
            AutoBrightnessMode mode = config_get_monitor_auto_brightness_mode(app_data.config,
                                                                              monitor_get_config_key(monitor));

            int target_brightness = -1;

            if (mode == AUTO_BRIGHTNESS_MODE_TIME_SCHEDULE) {
                /* Apply scheduled brightness to this monitor */
                target_brightness = scheduler_get_current_brightness(app_data.scheduler);
            } else if (mode == AUTO_BRIGHTNESS_MODE_LIGHT_SENSOR) {
                /* Apply light sensor-based brightness with hysteresis */
                if (light_sensor_is_available(app_data.light_sensor)) {
                    /* Use the already-loaded curve for this monitor (loaded when monitor was selected) */
                    double lux = light_sensor_read_lux(app_data.light_sensor);
                    if (lux >= 0) {
                        /* Get the last stable lux value used for this monitor */
                        double stable_lux = monitor_get_stable_lux(monitor);

                        /* Get configured hysteresis for this monitor (default: 5.0 lux) */
                        double lux_hysteresis = config_get_light_sensor_hysteresis(app_data.config,
                                                                                   monitor_get_config_key(monitor));
                        gboolean should_update = FALSE;

                        if (stable_lux < 0) {
                            /* First time setting brightness for this monitor */
                            should_update = TRUE;
                        } else if (lux < stable_lux - lux_hysteresis || lux > stable_lux + lux_hysteresis) {
                            /* Lux changed significantly, update brightness */
                            should_update = TRUE;
                        }

                        if (should_update) {
                            target_brightness = light_sensor_calculate_brightness(app_data.light_sensor, lux);
                            monitor_set_stable_lux(monitor, lux);

                            if (monitor == app_data.current_monitor) {
                                g_debug("Light sensor: %.1f lux -> %d%% brightness (was %.1f lux)",
                                        lux, target_brightness, stable_lux);
                            }
                        } else {
                            /* Within hysteresis zone, keep current brightness target */
                            if (monitor == app_data.current_monitor) {
                                g_debug("Light sensor: %.1f lux within hysteresis zone of %.1f lux (±%.1f), no change",
                                       lux, stable_lux, lux_hysteresis);
                            }
                            target_brightness = -1;  /* Don't update */
                        }
                    }
                }
            } else if (mode == AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY) {
                /* Apply laptop display-based brightness */
                if (laptop_backlight_is_available(app_data.laptop_backlight)) {
                    int laptop_brightness = laptop_backlight_read_brightness(app_data.laptop_backlight);
                    if (laptop_brightness >= 0) {
                        target_brightness = laptop_brightness;

                        /* Apply brightness offset */
                        int offset = config_get_monitor_brightness_offset(app_data.config,
                                                                          monitor_get_config_key(monitor));
                        target_brightness += offset;

                        /* Clamp to 0-100 range */
                        if (target_brightness < 0) target_brightness = 0;
                        if (target_brightness > 100) target_brightness = 100;

                        if (monitor == app_data.current_monitor) {
                            g_debug("Laptop display: %d%% + offset %d%% -> %d%% brightness",
                                    laptop_brightness, offset, target_brightness);
                        }
                    }
                }
            }

            /* Set target brightness for gradual transition */
            if (target_brightness >= 0) {
                monitor_set_target_brightness(monitor, target_brightness);

                if (monitor == app_data.current_monitor) {
                    g_debug("Set target brightness to %d%% (current: %d%%) for gradual transition",
                           target_brightness, monitor_get_current_brightness(monitor));
                }
            }
        }
    }

    /* Update tray icon to reflect current brightness and lux values after processing all monitors */
    update_tray_icon_label();

    /* Timer continues running for auto brightness adjustments */
    return TRUE; /* Continue timer */
}

/* Setup the user interface */
static void setup_ui(void)
{
    GtkWidget *vbox, *hbox;
    GtkWidget *monitor_frame, *brightness_frame, *auto_frame, *button_frame;
    GtkWidget *monitor_label, *refresh_button, *quit_button;
    
    /* Create main window */
    app_data.main_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app_data.main_window), "DDC Automatic Brightness");
    gtk_window_set_default_size(GTK_WINDOW(app_data.main_window), 500, 400);
    gtk_window_set_position(GTK_WINDOW(app_data.main_window), GTK_WIN_POS_CENTER);
    
    g_signal_connect(app_data.main_window, "destroy", 
                     G_CALLBACK(on_window_destroy), NULL);
    g_signal_connect(app_data.main_window, "delete-event",
                     G_CALLBACK(on_window_delete_event), NULL);
    
    /* Main container */
    vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 10);
    gtk_container_add(GTK_CONTAINER(app_data.main_window), vbox);
    
    /* Store reference to main vbox for sibling frames */
    GtkWidget *main_vbox = vbox;
    
    /* Monitor selection frame */
    monitor_frame = gtk_frame_new("Monitor");
    gtk_box_pack_start(GTK_BOX(main_vbox), monitor_frame, FALSE, FALSE, 0);

    vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 10);
    gtk_container_add(GTK_CONTAINER(monitor_frame), vbox);

    hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_box_pack_start(GTK_BOX(vbox), hbox, FALSE, FALSE, 0);

    monitor_label = gtk_label_new("Monitor:");
    gtk_box_pack_start(GTK_BOX(hbox), monitor_label, FALSE, FALSE, 0);

    app_data.monitor_combo = gtk_combo_box_text_new();
    gtk_box_pack_start(GTK_BOX(hbox), app_data.monitor_combo, TRUE, TRUE, 0);
    g_signal_connect(app_data.monitor_combo, "changed",
                     G_CALLBACK(on_monitor_changed), NULL);

    /* Refresh Monitors button inside the Monitor frame */
    refresh_button = gtk_button_new_with_label("Refresh Monitors");
    gtk_box_pack_start(GTK_BOX(vbox), refresh_button, FALSE, FALSE, 0);
    g_signal_connect(refresh_button, "clicked",
                     G_CALLBACK(on_refresh_monitors_clicked), NULL);
    
    /* Brightness control frame */
    brightness_frame = gtk_frame_new("Brightness Control");
    gtk_box_pack_start(GTK_BOX(main_vbox), brightness_frame, FALSE, FALSE, 0);
    
    vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 10);
    gtk_container_add(GTK_CONTAINER(brightness_frame), vbox);
    
    app_data.brightness_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 100, 1);
    gtk_scale_set_draw_value(GTK_SCALE(app_data.brightness_scale), FALSE);
    gtk_box_pack_start(GTK_BOX(vbox), app_data.brightness_scale, FALSE, FALSE, 0);
    g_signal_connect(app_data.brightness_scale, "value-changed", 
                     G_CALLBACK(on_brightness_changed), NULL);
    
    app_data.brightness_label = gtk_label_new("50%");
    gtk_box_pack_start(GTK_BOX(vbox), app_data.brightness_label, FALSE, FALSE, 0);
    
    /* Auto brightness frame */
    auto_frame = gtk_frame_new("Automatic Brightness");
    gtk_box_pack_start(GTK_BOX(main_vbox), auto_frame, FALSE, FALSE, 0);

    vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 10);
    gtk_container_add(GTK_CONTAINER(auto_frame), vbox);

    /* Radio buttons for auto brightness mode */
    app_data.auto_brightness_disabled_radio = gtk_radio_button_new_with_label(NULL, "Disabled");
    gtk_box_pack_start(GTK_BOX(vbox), app_data.auto_brightness_disabled_radio, FALSE, FALSE, 0);
    g_signal_connect(app_data.auto_brightness_disabled_radio, "toggled",
                     G_CALLBACK(on_auto_brightness_mode_changed), NULL);

    /* Time-based schedule option with configure button */
    GSList *radio_group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(app_data.auto_brightness_disabled_radio));
    GtkWidget *schedule_hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(vbox), schedule_hbox, FALSE, FALSE, 0);

    app_data.auto_brightness_schedule_radio = gtk_radio_button_new_with_label(radio_group, "Time-based schedule");
    gtk_box_pack_start(GTK_BOX(schedule_hbox), app_data.auto_brightness_schedule_radio, TRUE, TRUE, 0);
    g_signal_connect(app_data.auto_brightness_schedule_radio, "toggled",
                     G_CALLBACK(on_auto_brightness_mode_changed), NULL);

    app_data.schedule_button = gtk_button_new_with_label("Configure Schedule");
    gtk_widget_set_size_request(app_data.schedule_button, 160, -1);
    gtk_box_pack_start(GTK_BOX(schedule_hbox), app_data.schedule_button, FALSE, FALSE, 0);
    g_signal_connect(app_data.schedule_button, "clicked",
                     G_CALLBACK(on_schedule_clicked), NULL);

    /* Ambient light sensor option with configure button */
    radio_group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(app_data.auto_brightness_schedule_radio));
    GtkWidget *sensor_hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(vbox), sensor_hbox, FALSE, FALSE, 0);

    app_data.auto_brightness_sensor_radio = gtk_radio_button_new_with_label(radio_group, "Ambient light sensor");
    gtk_box_pack_start(GTK_BOX(sensor_hbox), app_data.auto_brightness_sensor_radio, TRUE, TRUE, 0);
    g_signal_connect(app_data.auto_brightness_sensor_radio, "toggled",
                     G_CALLBACK(on_auto_brightness_mode_changed), NULL);

    app_data.curve_button = gtk_button_new_with_label("Configure Curve");
    gtk_widget_set_size_request(app_data.curve_button, 160, -1);
    gtk_box_pack_start(GTK_BOX(sensor_hbox), app_data.curve_button, FALSE, FALSE, 0);
    g_signal_connect(app_data.curve_button, "clicked",
                     G_CALLBACK(on_curve_clicked), NULL);

    /* Disable sensor option if no sensor available */
    if (!light_sensor_is_available(app_data.light_sensor)) {
        gtk_widget_set_sensitive(app_data.auto_brightness_sensor_radio, FALSE);
        gtk_widget_set_sensitive(app_data.curve_button, FALSE);
        gtk_widget_set_tooltip_text(app_data.auto_brightness_sensor_radio,
                                   "No ambient light sensor detected on this system");
    }

    /* Follow main display option with brightness offset */
    radio_group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(app_data.auto_brightness_sensor_radio));
    GtkWidget *laptop_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_box_pack_start(GTK_BOX(vbox), laptop_vbox, FALSE, FALSE, 0);

    app_data.auto_brightness_laptop_radio = gtk_radio_button_new_with_label(radio_group, "Follow main display");
    gtk_box_pack_start(GTK_BOX(laptop_vbox), app_data.auto_brightness_laptop_radio, FALSE, FALSE, 0);
    g_signal_connect(app_data.auto_brightness_laptop_radio, "toggled",
                     G_CALLBACK(on_auto_brightness_mode_changed), NULL);

    /* Brightness offset section (indented under "Follow main display") */
    GtkWidget *offset_hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_box_pack_start(GTK_BOX(laptop_vbox), offset_hbox, FALSE, FALSE, 0);
    gtk_widget_set_margin_start(offset_hbox, 30);  /* Indent to show it belongs to "Follow main display" */

    GtkWidget *offset_label_text = gtk_label_new("Brightness offset:");
    gtk_box_pack_start(GTK_BOX(offset_hbox), offset_label_text, FALSE, FALSE, 0);

    app_data.brightness_offset_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, -20, 20, 1);
    gtk_scale_set_draw_value(GTK_SCALE(app_data.brightness_offset_scale), FALSE);
    gtk_widget_set_size_request(app_data.brightness_offset_scale, 150, -1);
    gtk_box_pack_start(GTK_BOX(offset_hbox), app_data.brightness_offset_scale, TRUE, TRUE, 0);
    g_signal_connect(app_data.brightness_offset_scale, "value-changed",
                     G_CALLBACK(on_brightness_offset_changed), NULL);

    app_data.brightness_offset_label = gtk_label_new("0%");
    gtk_widget_set_size_request(app_data.brightness_offset_label, 50, -1);
    gtk_box_pack_start(GTK_BOX(offset_hbox), app_data.brightness_offset_label, FALSE, FALSE, 0);

    /* Disable main display option if no laptop backlight available */
    if (!laptop_backlight_is_available(app_data.laptop_backlight)) {
        gtk_widget_set_sensitive(app_data.auto_brightness_laptop_radio, FALSE);
        gtk_widget_set_sensitive(offset_hbox, FALSE);
        gtk_widget_set_tooltip_text(app_data.auto_brightness_laptop_radio,
                                   "No main display backlight detected on this system");
    }

    /* Startup options frame */
    GtkWidget *startup_frame = gtk_frame_new("Options");
    gtk_box_pack_start(GTK_BOX(main_vbox), startup_frame, FALSE, FALSE, 0);
    
    GtkWidget *startup_vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_container_set_border_width(GTK_CONTAINER(startup_vbox), 10);
    gtk_container_add(GTK_CONTAINER(startup_frame), startup_vbox);
    
    app_data.start_minimized_check = gtk_check_button_new_with_label("Start minimized to system tray");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.start_minimized_check), 
                                config_get_start_minimized(app_data.config));
    gtk_box_pack_start(GTK_BOX(startup_vbox), app_data.start_minimized_check, FALSE, FALSE, 0);
    g_signal_connect(app_data.start_minimized_check, "toggled", 
                     G_CALLBACK(on_start_minimized_toggled), NULL);
    
    app_data.show_brightness_tray_check = gtk_check_button_new_with_label("Show brightness level in tray icon");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.show_brightness_tray_check),
                                config_get_show_brightness_in_tray(app_data.config));
    gtk_box_pack_start(GTK_BOX(startup_vbox), app_data.show_brightness_tray_check, FALSE, FALSE, 0);
    g_signal_connect(app_data.show_brightness_tray_check, "toggled",
                     G_CALLBACK(on_show_brightness_tray_toggled), NULL);

    app_data.show_light_level_tray_check = gtk_check_button_new_with_label("Show ambient light level in tray icon");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.show_light_level_tray_check),
                                config_get_show_light_level_in_tray(app_data.config));
    gtk_box_pack_start(GTK_BOX(startup_vbox), app_data.show_light_level_tray_check, FALSE, FALSE, 0);
    g_signal_connect(app_data.show_light_level_tray_check, "toggled",
                     G_CALLBACK(on_show_light_level_tray_toggled), NULL);

    /* Disable light level option if no sensor available */
    if (!light_sensor_is_available(app_data.light_sensor)) {
        gtk_widget_set_sensitive(app_data.show_light_level_tray_check, FALSE);
        gtk_widget_set_tooltip_text(app_data.show_light_level_tray_check,
                                   "No ambient light sensor detected on this system");
    }

    /* Button frame */
    button_frame = gtk_frame_new(NULL);
    gtk_frame_set_shadow_type(GTK_FRAME(button_frame), GTK_SHADOW_NONE);
    gtk_box_pack_start(GTK_BOX(main_vbox), button_frame, FALSE, FALSE, 0);

    hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);
    gtk_container_add(GTK_CONTAINER(button_frame), hbox);

    GtkWidget *about_button = gtk_button_new_with_label("About");
    gtk_box_pack_start(GTK_BOX(hbox), about_button, FALSE, FALSE, 0);
    g_signal_connect(about_button, "clicked",
                     G_CALLBACK(on_about_clicked), NULL);

    quit_button = gtk_button_new_with_label("Quit");
    gtk_box_pack_end(GTK_BOX(hbox), quit_button, FALSE, FALSE, 0);
    g_signal_connect(quit_button, "clicked",
                     G_CALLBACK(on_window_destroy), NULL);
}

/* Check if a monitor is controllable (external and DDC/CI works) */
static gboolean monitor_is_controllable(Monitor *monitor)
{
    if (!monitor) {
        return FALSE;
    }

    /* Internal monitors are not controllable via DDC/CI */
    if (monitor_is_internal(monitor)) {
        g_debug("Monitor %s is internal, not controllable", monitor_get_display_name(monitor));
        return FALSE;
    }

    /* Test if DDC/CI communication works by trying to read brightness */
    int brightness = monitor_get_brightness(monitor);
    if (brightness < 0) {
        g_debug("Monitor %s DDC/CI read failed, not controllable", monitor_get_display_name(monitor));
        return FALSE;
    }

    g_message("Monitor %s is controllable (brightness: %d%%)", monitor_get_display_name(monitor), brightness);
    return TRUE;
}

/* Filter monitor list to only include controllable monitors */
static MonitorList* filter_controllable_monitors(MonitorList *all_monitors)
{
    if (!all_monitors) {
        return NULL;
    }

    MonitorList *filtered = monitor_list_new();
    int total_count = monitor_list_get_count(all_monitors);
    int controllable_count = 0;

    g_message("Filtering %d detected monitors for controllability...", total_count);

    for (int i = 0; i < total_count; i++) {
        Monitor *monitor = monitor_list_get_monitor(all_monitors, i);

        if (monitor_is_controllable(monitor)) {
            /* Create a new monitor instance with the same data */
            Monitor *filtered_monitor = monitor_new(
                monitor_get_device_path(monitor),
                monitor_get_display_name(monitor)
            );
            monitor_set_internal(filtered_monitor, monitor_is_internal(monitor));
            monitor_set_available(filtered_monitor, monitor_is_available(monitor));
            if (monitor_get_model_name(monitor))
                monitor_set_model_name(filtered_monitor, monitor_get_model_name(monitor));
            if (monitor_get_drm_connector(monitor))
                monitor_set_drm_connector(filtered_monitor, monitor_get_drm_connector(monitor));
            if (strcmp(monitor_get_config_key(monitor), monitor_get_device_path(monitor)) != 0)
                monitor_set_config_key(filtered_monitor, monitor_get_config_key(monitor));

            monitor_list_add(filtered, filtered_monitor);
            controllable_count++;
        } else {
            g_message("Excluding non-controllable monitor: %s", monitor_get_display_name(monitor));
        }
    }

    g_message("Found %d controllable monitors out of %d total", controllable_count, total_count);
    return filtered;
}

/* For each external monitor that has no light sensor curve on its current I2C bus,
 * search for a curve stored under a different bus that was previously used by the
 * same monitor model and copy it across.  This handles the case where a hub
 * reconnect causes the kernel to assign a new /dev/i2c-N number. */
static void migrate_monitor_settings(void);

static void migrate_monitor_curves(void)
{
    if (!app_data.monitors || !app_data.config) return;

    GKeyFile *keyfile = config_get_keyfile(app_data.config);
    int count = monitor_list_get_count(app_data.monitors);

    for (int i = 0; i < count; i++) {
        Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
        if (monitor_is_internal(monitor)) continue;

        const char *device_path = monitor_get_device_path(monitor);
        const char *model_name  = monitor_get_model_name(monitor);

        /* Monitors with an EDID identity are handled by migrate_monitor_settings() */
        if (strcmp(monitor_get_config_key(monitor), device_path) != 0) continue;
        if (!model_name || model_name[0] == '\0') continue;

        /* Always record the model name for the current bus so future calls can find it */
        config_set_monitor_model_name(app_data.config, device_path, model_name);

        /* If this bus already has a curve, nothing to do */
        LightSensorCurvePoint *existing = NULL;
        int existing_count = 0;
        if (config_load_light_sensor_curve(app_data.config, device_path, &existing, &existing_count)) {
            g_free(existing);
            continue;
        }

        /* Search all LightSensorCurve_* groups for a matching model name on another bus */
        gsize n_groups = 0;
        char **groups = g_key_file_get_groups(keyfile, &n_groups);
        if (!groups) continue;

        for (gsize g = 0; g < n_groups; g++) {
            if (!g_str_has_prefix(groups[g], "LightSensorCurve_")) continue;

            const char *old_path = groups[g] + strlen("LightSensorCurve_");
            if (strcmp(old_path, device_path) == 0) continue;

            /* Only migrate from buses whose device is no longer present */
            if (access(old_path, F_OK) == 0) continue;

            char *old_model = config_get_monitor_model_name(app_data.config, old_path);
            if (!old_model) continue;

            gboolean match = (strcmp(old_model, model_name) == 0);
            g_free(old_model);
            if (!match) continue;

            LightSensorCurvePoint *old_points = NULL;
            int old_count = 0;
            if (!config_load_light_sensor_curve(app_data.config, old_path, &old_points, &old_count))
                continue;

            double hysteresis = config_get_light_sensor_hysteresis(app_data.config, old_path);
            config_save_light_sensor_curve(app_data.config, device_path, old_points, old_count);
            config_set_light_sensor_hysteresis(app_data.config, device_path, hysteresis);
            g_free(old_points);

            g_message("Migrated light sensor curve from %s to %s (model: %s)",
                      old_path, device_path, model_name);
            break;
        }

        g_strfreev(groups);
    }
}

/* Move settings stored under a monitor's old bus key (/dev/i2c-N) to its EDID key
 * the first time it is seen with one, then drop the old keys so a different monitor
 * later on the same bus doesn't inherit them. */
static void migrate_monitor_settings(void)
{
    if (!app_data.monitors || !app_data.config) return;

    GKeyFile *kf = config_get_keyfile(app_data.config);
    gboolean changed = FALSE;

    for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
        Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
        const char *key = monitor_get_config_key(monitor);
        const char *path = monitor_get_device_path(monitor);
        if (!key || !path || strcmp(key, path) == 0) continue;

        static const char *suffixes[] = { "_auto_brightness_mode", "_auto_brightness", "_brightness_offset" };

        char *new_mode_key = g_strdup_printf("%s_auto_brightness_mode", key);
        gboolean has_new = g_key_file_has_key(kf, "Monitors", new_mode_key, NULL);
        g_free(new_mode_key);

        gboolean has_old = FALSE;
        for (gsize s = 0; s < G_N_ELEMENTS(suffixes); s++) {
            char *old_key = g_strdup_printf("%s%s", path, suffixes[s]);
            has_old |= g_key_file_has_key(kf, "Monitors", old_key, NULL);
            g_free(old_key);
        }

        if (has_old) {
            if (!has_new) {
                config_set_monitor_auto_brightness_mode(app_data.config, key,
                    config_get_monitor_auto_brightness_mode(app_data.config, path));
                config_set_monitor_brightness_offset(app_data.config, key,
                    config_get_monitor_brightness_offset(app_data.config, path));
                g_message("Migrated monitor settings from %s to %s", path, key);
            }
            for (gsize s = 0; s < G_N_ELEMENTS(suffixes); s++) {
                char *old_key = g_strdup_printf("%s%s", path, suffixes[s]);
                g_key_file_remove_key(kf, "Monitors", old_key, NULL);
                g_free(old_key);
            }
            changed = TRUE;
        }

        LightSensorCurvePoint *points = NULL;
        int count = 0;
        char *old_group = g_strdup_printf("LightSensorCurve_%s", path);
        if (g_key_file_has_group(kf, old_group)) {
            if (!config_load_light_sensor_curve(app_data.config, key, &points, &count) &&
                config_load_light_sensor_curve(app_data.config, path, &points, &count)) {
                config_save_light_sensor_curve(app_data.config, key, points, count);
                config_set_light_sensor_hysteresis(app_data.config, key,
                    config_get_light_sensor_hysteresis(app_data.config, path));
                g_message("Migrated light sensor curve from %s to %s", path, key);
            }
            g_free(points);
            g_key_file_remove_group(kf, old_group, NULL);
            changed = TRUE;
        }
        g_free(old_group);

        char *default_monitor = config_get_default_monitor(app_data.config);
        if (default_monitor && strcmp(default_monitor, path) == 0) {
            config_set_default_monitor(app_data.config, key);
            changed = TRUE;
        }
        g_free(default_monitor);
    }

    if (changed) {
        request_config_save();
    }
}

/* Load available monitors */
static void load_monitors(void)
{
    if (!session_is_active()) {
        g_message("Session is not in the foreground, skipping monitor detection");
        app_data.session_was_inactive = TRUE;
        return;
    }

    /* Clear existing monitors */
    if (app_data.monitors) {
        monitor_list_free(app_data.monitors);
        app_data.monitors = NULL;
        app_data.current_monitor = NULL;
    }

    /* Clear combo box */
    GtkTreeModel *model = gtk_combo_box_get_model(GTK_COMBO_BOX(app_data.monitor_combo));
    if (model) {
        gtk_list_store_clear(GTK_LIST_STORE(model));
    }

    /* Detect all monitors */
    MonitorList *all_monitors = monitor_detect_all();

    if (!all_monitors || monitor_list_get_count(all_monitors) == 0) {
        g_message("No monitors detected");
        app_data.monitors_found = FALSE;

        /* Start retry timer if this is the initial load (retry_attempt == 0) */
        if (app_data.monitor_retry_attempt == 0) {
            app_data.monitor_retry_attempt = 1;
            app_data.monitor_retry_timer = g_timeout_add_seconds(MONITOR_RETRY_INITIAL_SECONDS, load_monitors_with_retry, NULL);
            g_message("No monitors found on startup, will retry in %d seconds...", MONITOR_RETRY_INITIAL_SECONDS);
        }

#if HAVE_APPINDICATOR
        /* Update tray icon to reflect no monitors state */
        update_tray_icon_label();
#endif
        return;
    }

    /* Filter to only controllable monitors */
    app_data.monitors = filter_controllable_monitors(all_monitors);
    monitor_list_free(all_monitors);  /* Free the unfiltered list */

    if (!app_data.monitors || monitor_list_get_count(app_data.monitors) == 0) {
        g_message("No controllable monitors found");
        app_data.monitors_found = FALSE;

        /* Start retry timer if this is the initial load */
        if (app_data.monitor_retry_attempt == 0) {
            app_data.monitor_retry_attempt = 1;
            app_data.monitor_retry_timer = g_timeout_add_seconds(MONITOR_RETRY_INITIAL_SECONDS, load_monitors_with_retry, NULL);
            g_message("No controllable monitors found on startup, will retry in %d seconds...", MONITOR_RETRY_INITIAL_SECONDS);
        }

#if HAVE_APPINDICATOR
        /* Update tray icon to reflect no monitors state */
        update_tray_icon_label();
#endif
        return;
    }

    /* Controllable monitors found! */
    app_data.monitors_found = TRUE;

    /* Migrate any light sensor curves that moved to a new I2C bus */
    migrate_monitor_curves();
    migrate_monitor_settings();

    /* Cancel any pending retry timer */
    if (app_data.monitor_retry_timer > 0) {
        g_source_remove(app_data.monitor_retry_timer);
        app_data.monitor_retry_timer = 0;
        app_data.monitor_retry_attempt = 0;
        g_message("Controllable monitors detected successfully!");
    }

    /* Populate combo box with controllable monitors only */
    char *default_monitor = config_get_default_monitor(app_data.config);
    int default_index = -1;

    for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
        Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
        const char *display_name = monitor_get_display_name(monitor);
        const char *device_path = monitor_get_device_path(monitor);
        const char *config_key = monitor_get_config_key(monitor);

        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app_data.monitor_combo), display_name);

        /* Check if this is the previously selected monitor */
        if (default_monitor && (strcmp(config_key, default_monitor) == 0 ||
                                strcmp(device_path, default_monitor) == 0)) {
            default_index = i;
        }
    }

    g_free(default_monitor);

    /* Select monitor: restore previous selection or select first */
    if (default_index >= 0) {
        g_message("Restoring previously selected monitor at index %d", default_index);
        gtk_combo_box_set_active(GTK_COMBO_BOX(app_data.monitor_combo), default_index);
    } else {
        g_message("No previous selection, selecting first monitor");
        gtk_combo_box_set_active(GTK_COMBO_BOX(app_data.monitor_combo), 0);
    }

#if HAVE_APPINDICATOR
    /* Update tray icon to reflect monitors found */
    update_tray_icon_label();
#endif
}

/* Retry monitor detection with delayed intervals */
static gboolean load_monitors_with_retry(gpointer data)
{
    (void)data;

    /* Clear the timer ID since it's about to complete */
    app_data.monitor_retry_timer = 0;

    if (!session_is_active()) {
        g_message("Session is not in the foreground, skipping monitor detection retry");
        app_data.session_was_inactive = TRUE;
        app_data.monitor_retry_attempt = 0;
        return FALSE;
    }

    /* Try to detect monitors again */
    g_message("Retrying monitor detection (attempt %d)...", app_data.monitor_retry_attempt);

    /* Temporarily increase retry attempt to avoid triggering another retry from load_monitors */
    int saved_attempt = app_data.monitor_retry_attempt;
    app_data.monitor_retry_attempt = -1;  /* Special value to indicate retry in progress */

    /* Clear existing monitors */
    if (app_data.monitors) {
        monitor_list_free(app_data.monitors);
        app_data.monitors = NULL;
        app_data.current_monitor = NULL;
    }

    /* Clear combo box */
    GtkTreeModel *model = gtk_combo_box_get_model(GTK_COMBO_BOX(app_data.monitor_combo));
    if (model) {
        gtk_list_store_clear(GTK_LIST_STORE(model));
    }

    /* Detect all monitors */
    MonitorList *all_monitors = monitor_detect_all();

    if (!all_monitors || monitor_list_get_count(all_monitors) == 0) {
        /* Restore attempt counter */
        app_data.monitor_retry_attempt = saved_attempt;

        /* Schedule next retry based on attempt number */
        if (app_data.monitor_retry_attempt == 1) {
            /* Second attempt: retry after 90 seconds from startup (60 more seconds) */
            app_data.monitor_retry_attempt = 2;
            app_data.monitor_retry_timer = g_timeout_add_seconds(60, load_monitors_with_retry, NULL);
            g_message("No monitors found on retry 1, will retry in 60 seconds...");
        } else if (app_data.monitor_retry_attempt == 2) {
            /* Third attempt: retry after 180 seconds from startup (90 more seconds) */
            app_data.monitor_retry_attempt = 3;
            app_data.monitor_retry_timer = g_timeout_add_seconds(90, load_monitors_with_retry, NULL);
            g_message("No monitors found on retry 2, will retry in 90 seconds...");
        } else {
            /* Final attempt failed, stop retrying */
            app_data.monitor_retry_attempt = 0;
            app_data.monitors_found = FALSE;
            g_message("All monitor detection attempts failed");

#if HAVE_APPINDICATOR
            /* Update tray icon to reflect no monitors state */
            update_tray_icon_label();
#endif
        }

        return FALSE; /* Stop the current timer */
    }

    /* Filter to only controllable monitors */
    app_data.monitors = filter_controllable_monitors(all_monitors);
    monitor_list_free(all_monitors);  /* Free the unfiltered list */

    if (!app_data.monitors || monitor_list_get_count(app_data.monitors) == 0) {
        g_message("No controllable monitors found on retry");
        /* Restore attempt counter */
        app_data.monitor_retry_attempt = saved_attempt;

        /* Schedule next retry based on attempt number */
        if (app_data.monitor_retry_attempt == 1) {
            app_data.monitor_retry_attempt = 2;
            app_data.monitor_retry_timer = g_timeout_add_seconds(60, load_monitors_with_retry, NULL);
            g_message("No controllable monitors found on retry 1, will retry in 60 seconds...");
        } else if (app_data.monitor_retry_attempt == 2) {
            app_data.monitor_retry_attempt = 3;
            app_data.monitor_retry_timer = g_timeout_add_seconds(90, load_monitors_with_retry, NULL);
            g_message("No controllable monitors found on retry 2, will retry in 90 seconds...");
        } else {
            app_data.monitor_retry_attempt = 0;
            app_data.monitors_found = FALSE;
            g_message("All controllable monitor detection attempts failed");

#if HAVE_APPINDICATOR
            update_tray_icon_label();
#endif
        }

        return FALSE;
    }

    /* Controllable monitors found! */
    app_data.monitors_found = TRUE;
    app_data.monitor_retry_attempt = 0;
    g_message("Controllable monitors detected successfully on retry!");

    /* Migrate any light sensor curves that moved to a new I2C bus */
    migrate_monitor_curves();
    migrate_monitor_settings();

    /* Populate combo box with controllable monitors only */
    char *default_monitor = config_get_default_monitor(app_data.config);
    int default_index = -1;

    for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
        Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
        const char *display_name = monitor_get_display_name(monitor);
        const char *device_path = monitor_get_device_path(monitor);
        const char *config_key = monitor_get_config_key(monitor);

        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app_data.monitor_combo), display_name);

        /* Check if this is the previously selected monitor */
        if (default_monitor && (strcmp(config_key, default_monitor) == 0 ||
                                strcmp(device_path, default_monitor) == 0)) {
            default_index = i;
        }
    }

    g_free(default_monitor);

    /* Select monitor: restore previous selection or select first */
    if (default_index >= 0) {
        g_message("Restoring previously selected monitor at index %d", default_index);
        gtk_combo_box_set_active(GTK_COMBO_BOX(app_data.monitor_combo), default_index);
    } else {
        g_message("No previous selection, selecting first monitor");
        gtk_combo_box_set_active(GTK_COMBO_BOX(app_data.monitor_combo), 0);
    }

#if HAVE_APPINDICATOR
    /* Update tray icon to reflect monitors found */
    update_tray_icon_label();
#endif

    return FALSE; /* Stop the timer */
}

/* Immediately re-check monitor availability (for hardware disconnect events) */
static gboolean recheck_monitors_immediately(gpointer data)
{
    (void)data;

    /* Clear the timer ID since we're executing now */
    app_data.recheck_timer_id = 0;

    g_message("Re-checking monitor availability");

    /* Cancel any pending retry timer */
    if (app_data.monitor_retry_timer > 0) {
        g_source_remove(app_data.monitor_retry_timer);
        app_data.monitor_retry_timer = 0;
    }

    /* Set retry attempt to avoid triggering another retry from load_monitors */
    app_data.monitor_retry_attempt = -2;  /* Special value for manual/auto refresh */

    /* Re-run monitor detection - this will properly filter and select monitors */
    load_monitors();

    /* Reset retry attempt */
    app_data.monitor_retry_attempt = 0;

    return FALSE; /* Single execution */
}

/* Auto-refresh monitors when DDC communication fails.
 *
 * Instead of immediately re-probing via ddccontrol -p (which adds more traffic
 * to an already-failing DDC/AUX channel and can cascade into a link collapse),
 * we enter a cooldown period and let udev events or the cooldown timer trigger
 * re-detection once the DP link has had time to recover.
 */
static gboolean clear_monitors_after_failure_idle(gpointer data)
{
    (void)data;
    /* Clear monitor state without running ddccontrol -p */
    if (app_data.monitors) {
        monitor_list_free(app_data.monitors);
        app_data.monitors = NULL;
    }
    app_data.current_monitor = NULL;
    app_data.monitors_found = FALSE;

    GtkTreeModel *model = gtk_combo_box_get_model(GTK_COMBO_BOX(app_data.monitor_combo));
    if (model) {
        gtk_list_store_clear(GTK_LIST_STORE(model));
    }

    gtk_range_set_value(GTK_RANGE(app_data.brightness_scale), 50);
    update_brightness_display();

#if HAVE_APPINDICATOR
    update_tray_icon_label();
#endif
    return G_SOURCE_REMOVE;
}

static gboolean auto_refresh_monitors_on_failure(void)
{
    /* Rate limiting: prevent entering cooldown more than once per second */
    static time_t last_refresh_time = 0;
    time_t current_time = time(NULL);

    if (current_time - last_refresh_time < MONITOR_REFRESH_RATE_LIMIT_SECONDS) {
        return FALSE;
    }

    last_refresh_time = current_time;

    /* If already in cooldown, don't reset the timer */
    if (current_time < app_data.ddc_cooldown_until) {
        return FALSE;
    }

    /* Enter DDC cooldown: stop all DDC traffic so the DP link can recover */
    app_data.ddc_cooldown_until = current_time + DDC_COOLDOWN_SECONDS;
    g_message("DDC communication failed — entering %ds cooldown to protect DP link",
              DDC_COOLDOWN_SECONDS);

    /* Clear monitor state on the next main-loop pass, not here: this runs from
     * inside a brightness write, and the caller (e.g. the transition loop) still
     * holds the Monitor pointer. Freeing the list here was a use-after-free
     * (g_atomic_ref_count assertions on 2026-12-07). */
    g_idle_add(clear_monitors_after_failure_idle, NULL);

    /* Schedule re-detection after cooldown; udev events may also trigger it sooner */
    if (app_data.recheck_timer_id > 0) {
        g_source_remove(app_data.recheck_timer_id);
    }
    app_data.recheck_timer_id = g_timeout_add_seconds(DDC_COOLDOWN_SECONDS,
                                                       recheck_monitors_immediately, NULL);
    return FALSE;
}

/* Update brightness percentage display */
static void update_brightness_display(void)
{
    int brightness = (int)gtk_range_get_value(GTK_RANGE(app_data.brightness_scale));
    char text[16];
    snprintf(text, sizeof(text), "%d%%", brightness);
    gtk_label_set_text(GTK_LABEL(app_data.brightness_label), text);
    
#if HAVE_APPINDICATOR
    /* Update tray icon and menu */
    update_tray_icon_label();
    update_indicator_menu();
#endif
}

/* Window delete event handler */
static gboolean on_window_delete_event(GtkWidget *widget, GdkEvent *event, gpointer data)
{
    (void)widget; (void)event; (void)data;
    
#if HAVE_APPINDICATOR
    /* Hide to tray instead of closing if tray is available */
    gtk_widget_hide(app_data.main_window);
    return TRUE; /* Don't propagate the event */
#else
    /* No tray available, quit the application */
    gtk_main_quit();
    return FALSE;
#endif
}

/* Start minimized checkbox toggled */
static void on_start_minimized_toggled(GtkToggleButton *button, gpointer data)
{
    (void)data;
    gboolean enabled = gtk_toggle_button_get_active(button);
    config_set_start_minimized(app_data.config, enabled);
    config_save(app_data.config);
}

/* Show brightness in tray checkbox toggled */
static void on_show_brightness_tray_toggled(GtkToggleButton *button, gpointer data)
{
    (void)data;
    gboolean enabled = gtk_toggle_button_get_active(button);
    config_set_show_brightness_in_tray(app_data.config, enabled);
    config_save(app_data.config);

#if HAVE_APPINDICATOR
    /* Update tray icon label immediately */
    update_tray_icon_label();
#endif
}

/* Show light level in tray checkbox toggled */
static void on_show_light_level_tray_toggled(GtkToggleButton *button, gpointer data)
{
    (void)data;
    gboolean enabled = gtk_toggle_button_get_active(button);
    config_set_show_light_level_in_tray(app_data.config, enabled);
    config_save(app_data.config);

#if HAVE_APPINDICATOR
    /* Update tray icon label immediately */
    update_tray_icon_label();
#endif
}

#if HAVE_APPINDICATOR

/* Setup tray indicator */
static void setup_tray_indicator(void)
{
    /* Create indicator */
    app_data.indicator = app_indicator_new("ddc-automatic-brightness",
                                          "brightness-control", 
                                          APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
    
    /* Set icon - try multiple locations and sizes */
    char *base_paths[] = {
        "/usr/local/share/pixmaps/ddc-automatic-brightness-icon",
        g_build_filename(g_get_home_dir(), ".local/share/pixmaps/ddc-automatic-brightness-icon", NULL),
        g_build_filename(g_get_current_dir(), "ddc-automatic-brightness-icon", NULL),
        g_build_filename(g_get_current_dir(), "..", "ddc-automatic-brightness-icon", NULL),
        NULL
    };
    
    /* Try different icon sizes for better tray compatibility */
    const char *sizes[] = {"", "-24", "-22", "-32", "-16", NULL};
    
    gboolean icon_set = FALSE;
    for (int i = 0; base_paths[i] != NULL && !icon_set; i++) {
        for (int j = 0; sizes[j] != NULL && !icon_set; j++) {
            char *full_path = g_strdup_printf("%s%s.png", base_paths[i], sizes[j]);
            if (g_file_test(full_path, G_FILE_TEST_EXISTS)) {
                g_message("Using icon from: %s", full_path);
                app_indicator_set_icon_full(app_data.indicator, full_path, "DDC Brightness");
                icon_set = TRUE;
            }
            g_free(full_path);
        }
    }
    
    if (!icon_set) {
        g_message("Icon file not found, using theme icon");
        /* Fallback to theme icons */
        if (gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), "display-brightness-symbolic")) {
            app_indicator_set_icon(app_data.indicator, "display-brightness-symbolic");
        } else if (gtk_icon_theme_has_icon(gtk_icon_theme_get_default(), "brightness-control")) {
            app_indicator_set_icon(app_data.indicator, "brightness-control");
        } else {
            app_indicator_set_icon(app_data.indicator, "display");
        }
    }
    
    /* Free dynamically allocated paths */
    for (int i = 1; base_paths[i] != NULL && i <= 3; i++) {
        g_free(base_paths[i]);
    }
    
    /* Set status */
    app_indicator_set_status(app_data.indicator, APP_INDICATOR_STATUS_ACTIVE);
    
    /* Create menu */
    app_data.indicator_menu = gtk_menu_new();
    
    /* Brightness submenu */
    GtkWidget *brightness_item = gtk_menu_item_new_with_label("Brightness");
    GtkWidget *brightness_submenu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(brightness_item), brightness_submenu);
    
    GtkWidget *brightness_20 = gtk_menu_item_new_with_label("20%");
    GtkWidget *brightness_25 = gtk_menu_item_new_with_label("25%");
    GtkWidget *brightness_35 = gtk_menu_item_new_with_label("35%");
    GtkWidget *brightness_50 = gtk_menu_item_new_with_label("50%");
    GtkWidget *brightness_70 = gtk_menu_item_new_with_label("70%");
    GtkWidget *brightness_100 = gtk_menu_item_new_with_label("100%");
    
    gtk_menu_shell_append(GTK_MENU_SHELL(brightness_submenu), brightness_20);
    gtk_menu_shell_append(GTK_MENU_SHELL(brightness_submenu), brightness_25);
    gtk_menu_shell_append(GTK_MENU_SHELL(brightness_submenu), brightness_35);
    gtk_menu_shell_append(GTK_MENU_SHELL(brightness_submenu), brightness_50);
    gtk_menu_shell_append(GTK_MENU_SHELL(brightness_submenu), brightness_70);
    gtk_menu_shell_append(GTK_MENU_SHELL(brightness_submenu), brightness_100);
    
    g_signal_connect(brightness_20, "activate", G_CALLBACK(on_indicator_brightness_20), NULL);
    g_signal_connect(brightness_25, "activate", G_CALLBACK(on_indicator_brightness_25), NULL);
    g_signal_connect(brightness_35, "activate", G_CALLBACK(on_indicator_brightness_35), NULL);
    g_signal_connect(brightness_50, "activate", G_CALLBACK(on_indicator_brightness_50), NULL);
    g_signal_connect(brightness_70, "activate", G_CALLBACK(on_indicator_brightness_70), NULL);
    g_signal_connect(brightness_100, "activate", G_CALLBACK(on_indicator_brightness_100), NULL);
    
    /* Auto brightness section header (non-interactive label) */
    GtkWidget *auto_brightness_label = gtk_menu_item_new_with_label("Auto Brightness:");
    gtk_widget_set_sensitive(auto_brightness_label, FALSE);  /* Make it non-clickable */

    /* Auto brightness options (always visible, no submenu) */
    GtkWidget *auto_schedule = gtk_check_menu_item_new_with_label("  Time-based schedule");
    GtkWidget *auto_sensor = gtk_check_menu_item_new_with_label("  Ambient light sensor");
    GtkWidget *auto_main_display = gtk_check_menu_item_new_with_label("  Follow main display");

    g_signal_connect(auto_schedule, "activate", G_CALLBACK(on_indicator_auto_schedule), NULL);
    g_signal_connect(auto_sensor, "activate", G_CALLBACK(on_indicator_auto_sensor), NULL);
    g_signal_connect(auto_main_display, "activate", G_CALLBACK(on_indicator_auto_main_display), NULL);

    /* Disable sensor option if not available */
    if (!light_sensor_is_available(app_data.light_sensor)) {
        gtk_widget_set_sensitive(auto_sensor, FALSE);
    }

    /* Disable main display option if not available */
    if (!laptop_backlight_is_available(app_data.laptop_backlight)) {
        gtk_widget_set_sensitive(auto_main_display, FALSE);
    }

    /* Separator */
    GtkWidget *separator1 = gtk_separator_menu_item_new();

    /* Show window */
    GtkWidget *show_item = gtk_menu_item_new_with_label("Show Window");
    g_signal_connect(show_item, "activate", G_CALLBACK(on_indicator_show_window), NULL);

    /* Separator */
    GtkWidget *separator2 = gtk_separator_menu_item_new();

    /* Quit */
    GtkWidget *quit_item = gtk_menu_item_new_with_label("Quit");
    g_signal_connect(quit_item, "activate", G_CALLBACK(on_indicator_quit), NULL);

    /* Add items to menu */
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), brightness_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), auto_brightness_label);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), auto_schedule);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), auto_sensor);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), auto_main_display);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), separator1);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), show_item);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), separator2);
    gtk_menu_shell_append(GTK_MENU_SHELL(app_data.indicator_menu), quit_item);
    
    /* Connect signal to update menu when it's shown */
    g_signal_connect(app_data.indicator_menu, "show", G_CALLBACK(on_indicator_menu_show), NULL);

    /* Show all menu items */
    gtk_widget_show_all(app_data.indicator_menu);

    /* Set menu */
    app_indicator_set_menu(app_data.indicator, GTK_MENU(app_data.indicator_menu));
}

/* Helper function for indicator brightness callbacks */
static void set_brightness_from_indicator(int brightness)
{
    if (app_data.current_monitor) {
        /* Disable auto brightness and save config immediately */
        config_set_monitor_auto_brightness_mode(app_data.config,
                                                monitor_get_config_key(app_data.current_monitor),
                                                AUTO_BRIGHTNESS_MODE_DISABLED);
        request_config_save();

        monitor_set_brightness_with_retry(app_data.current_monitor, brightness, auto_refresh_monitors_on_failure);
        app_data.updating_from_auto = TRUE;
        gtk_range_set_value(GTK_RANGE(app_data.brightness_scale), brightness);
        app_data.updating_from_auto = FALSE;

        /* Update UI - this will now reflect the disabled mode in the menu */
        if (!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_disabled_radio))) {
            gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_disabled_radio), TRUE);
        }

        update_brightness_display();
    }
}

/* Indicator brightness callbacks */
static void on_indicator_brightness_20(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    set_brightness_from_indicator(20);
}

static void on_indicator_brightness_25(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    set_brightness_from_indicator(25);
}

static void on_indicator_brightness_50(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    set_brightness_from_indicator(50);
}

static void on_indicator_brightness_35(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    set_brightness_from_indicator(35);
}

static void on_indicator_brightness_70(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    set_brightness_from_indicator(70);
}

static void on_indicator_brightness_100(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    set_brightness_from_indicator(100);
}

/* Deferred mode change callback - does the heavy I/O work after UI updates
 * This is called for MANUAL mode changes (user clicking), so brightness should change INSTANTLY.
 * Automatic adjustments (60s timer) use their own path with gradual transitions. */
static gboolean deferred_mode_change_callback(gpointer user_data)
{
    AutoBrightnessMode mode = GPOINTER_TO_INT(user_data);

    if (!app_data.current_monitor) {
        return FALSE;
    }

    int new_brightness = -1;

    /* Calculate the appropriate brightness based on the new mode */
    if (mode == AUTO_BRIGHTNESS_MODE_TIME_SCHEDULE) {
        /* Apply current scheduled brightness immediately */
        new_brightness = scheduler_get_current_brightness(app_data.scheduler);
        if (new_brightness >= 0) {
            g_message("Scheduled brightness: setting immediately to %d%%", new_brightness);
        }
    } else if (mode == AUTO_BRIGHTNESS_MODE_LIGHT_SENSOR) {
        /* Apply light sensor-based brightness immediately */
        if (light_sensor_is_available(app_data.light_sensor)) {
            /* Load the curve for this monitor */
            load_light_sensor_curve_for_monitor(monitor_get_config_key(app_data.current_monitor), "user mode change");

            double lux = light_sensor_read_lux(app_data.light_sensor);
            if (lux >= 0) {
                new_brightness = light_sensor_calculate_brightness(app_data.light_sensor, lux);
                if (new_brightness >= 0) {
                    /* Set stable lux when mode is first enabled */
                    monitor_set_stable_lux(app_data.current_monitor, lux);
                    g_message("Light sensor: %.1f lux -> %d%% brightness (mode enabled, applying immediately)",
                             lux, new_brightness);
                }
            }
        }
    } else if (mode == AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY) {
        /* Apply laptop display-based brightness immediately */
        if (laptop_backlight_is_available(app_data.laptop_backlight)) {
            int laptop_brightness = laptop_backlight_read_brightness(app_data.laptop_backlight);
            if (laptop_brightness >= 0) {
                /* Apply brightness offset */
                int offset = config_get_monitor_brightness_offset(app_data.config,
                                                                  monitor_get_config_key(app_data.current_monitor));
                new_brightness = laptop_brightness + offset;

                /* Clamp to 0-100 range */
                if (new_brightness < 0) new_brightness = 0;
                if (new_brightness > 100) new_brightness = 100;

                g_message("Laptop display: %d%% + offset %d%% -> %d%% brightness (applying immediately)",
                         laptop_brightness, offset, new_brightness);
            }
        }
    }

    /* Apply brightness IMMEDIATELY (not gradual) for manual mode changes */
    if (new_brightness >= 0) {
        monitor_set_brightness_with_retry(app_data.current_monitor, new_brightness, auto_refresh_monitors_on_failure);

        /* Clear any pending target brightness (no gradual transition needed) */
        monitor_set_target_brightness(app_data.current_monitor, -1);

        /* Update UI to reflect the new brightness (also updates tray icon and menu) */
        app_data.updating_from_auto = TRUE;
        gtk_range_set_value(GTK_RANGE(app_data.brightness_scale), new_brightness);
        app_data.updating_from_auto = FALSE;
        update_brightness_display();  /* This calls update_tray_icon_label() and update_indicator_menu() */
    }

    return FALSE; /* Remove this timeout callback after one execution */
}

static void on_indicator_auto_schedule(GtkMenuItem *item, gpointer data)
{
    (void)item;
    (void)data;
    if (app_data.current_monitor) {
        /* Save config directly without triggering radio button callback */
        config_set_monitor_auto_brightness_mode(app_data.config,
                                                monitor_get_config_key(app_data.current_monitor),
                                                AUTO_BRIGHTNESS_MODE_TIME_SCHEDULE);
        request_config_save();

        /* Update radio button without triggering its callback (to prevent duplicate work) */
        g_signal_handlers_block_by_func(app_data.auto_brightness_schedule_radio,
                                       G_CALLBACK(on_auto_brightness_mode_changed), NULL);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_schedule_radio), TRUE);
        g_signal_handlers_unblock_by_func(app_data.auto_brightness_schedule_radio,
                                         G_CALLBACK(on_auto_brightness_mode_changed), NULL);

#if HAVE_APPINDICATOR
        /* Update menu immediately to show new mode as active */
        update_indicator_menu();

        /* Schedule high-priority callback for I/O operations (runs within ~1ms) */
        g_timeout_add(1, deferred_mode_change_callback, GINT_TO_POINTER(AUTO_BRIGHTNESS_MODE_TIME_SCHEDULE));
#endif
    }
}

static void on_indicator_auto_sensor(GtkMenuItem *item, gpointer data)
{
    (void)item;
    (void)data;
    if (app_data.current_monitor && light_sensor_is_available(app_data.light_sensor)) {
        /* Save config directly without triggering radio button callback */
        config_set_monitor_auto_brightness_mode(app_data.config,
                                                monitor_get_config_key(app_data.current_monitor),
                                                AUTO_BRIGHTNESS_MODE_LIGHT_SENSOR);
        request_config_save();

        /* Update radio button without triggering its callback (to prevent duplicate work) */
        g_signal_handlers_block_by_func(app_data.auto_brightness_sensor_radio,
                                       G_CALLBACK(on_auto_brightness_mode_changed), NULL);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_sensor_radio), TRUE);
        g_signal_handlers_unblock_by_func(app_data.auto_brightness_sensor_radio,
                                         G_CALLBACK(on_auto_brightness_mode_changed), NULL);

#if HAVE_APPINDICATOR
        /* Update menu immediately to show new mode as active */
        update_indicator_menu();

        /* Schedule high-priority callback for I/O operations (runs within ~1ms) */
        g_timeout_add(1, deferred_mode_change_callback, GINT_TO_POINTER(AUTO_BRIGHTNESS_MODE_LIGHT_SENSOR));
#endif
    }
}

static void on_indicator_auto_main_display(GtkMenuItem *item, gpointer data)
{
    (void)item;
    (void)data;
    if (app_data.current_monitor && laptop_backlight_is_available(app_data.laptop_backlight)) {
        /* Save config directly without triggering radio button callback */
        config_set_monitor_auto_brightness_mode(app_data.config,
                                                monitor_get_config_key(app_data.current_monitor),
                                                AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY);
        request_config_save();

        /* Update radio button without triggering its callback (to prevent duplicate work) */
        g_signal_handlers_block_by_func(app_data.auto_brightness_laptop_radio,
                                       G_CALLBACK(on_auto_brightness_mode_changed), NULL);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app_data.auto_brightness_laptop_radio), TRUE);
        g_signal_handlers_unblock_by_func(app_data.auto_brightness_laptop_radio,
                                         G_CALLBACK(on_auto_brightness_mode_changed), NULL);

#if HAVE_APPINDICATOR
        /* Update menu immediately to show new mode as active */
        update_indicator_menu();

        /* Schedule high-priority callback for I/O operations (runs within ~1ms) */
        g_timeout_add(1, deferred_mode_change_callback, GINT_TO_POINTER(AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY));
#endif
    }
}

static void on_indicator_show_window(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    gtk_widget_show_all(app_data.main_window);
    gtk_window_present(GTK_WINDOW(app_data.main_window));
}

static void on_indicator_quit(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    gtk_main_quit();
}

static void update_tray_icon_label(void)
{
    if (!app_data.indicator) {
        return;
    }

    /* Check if monitors are available */
    if (!app_data.monitors_found || !app_data.current_monitor || !monitor_is_available(app_data.current_monitor)) {
        /* Show "X" to indicate no monitors found or current monitor unavailable */
        app_indicator_set_label(app_data.indicator, "X", "X");
        return;
    }

    gboolean show_brightness = config_get_show_brightness_in_tray(app_data.config);
    gboolean show_light_level = config_get_show_light_level_in_tray(app_data.config);

    /* Get actual current brightness from monitor (what was last sent to hardware) */
    int brightness = monitor_get_current_brightness(app_data.current_monitor);
    if (brightness < 0) {
        /* If current brightness unknown, fall back to slider value */
        brightness = (int)gtk_range_get_value(GTK_RANGE(app_data.brightness_scale));
    }

    /* Build label based on what's enabled */
    if (show_brightness && show_light_level && light_sensor_is_available(app_data.light_sensor)) {
        /* Show both brightness and light level */
        double lux = light_sensor_read_lux(app_data.light_sensor);

        if (lux >= 0) {
            char label[48];
            char lux_str[24];

            /* Format lux value */
            if (lux < 10) {
                snprintf(lux_str, sizeof(lux_str), "%.1f lx", lux);
            } else if (lux < 100) {
                snprintf(lux_str, sizeof(lux_str), "%.0f lx", lux);
            } else if (lux < 1000) {
                snprintf(lux_str, sizeof(lux_str), "%.0f lx", lux);
            } else {
                /* For values >= 1000, show in k (thousands) */
                snprintf(lux_str, sizeof(lux_str), "%.1fk lx", lux / 1000.0);
            }

            /* Combine both values */
            snprintf(label, sizeof(label), "%d%% | %s", brightness, lux_str);
            app_indicator_set_label(app_data.indicator, label, "100% | 9999 lx");
        } else {
            /* Sensor read failed, show only brightness */
            char label[16];
            snprintf(label, sizeof(label), "%d%%", brightness);
            app_indicator_set_label(app_data.indicator, label, "100%");
        }
    } else if (show_light_level && light_sensor_is_available(app_data.light_sensor)) {
        /* Show only ambient light level */
        double lux = light_sensor_read_lux(app_data.light_sensor);
        if (lux >= 0) {
            char label[32];
            if (lux < 10) {
                snprintf(label, sizeof(label), "%.1f lx", lux);
            } else if (lux < 100) {
                snprintf(label, sizeof(label), "%.0f lx", lux);
            } else if (lux < 1000) {
                snprintf(label, sizeof(label), "%.0f lx", lux);
            } else {
                /* For values >= 1000, show in k (thousands) */
                snprintf(label, sizeof(label), "%.1fk lx", lux / 1000.0);
            }
            app_indicator_set_label(app_data.indicator, label, "9999 lx");
        } else {
            /* Sensor read failed, clear label */
            app_indicator_set_label(app_data.indicator, "", "");
        }
    } else if (show_brightness && app_data.current_monitor) {
        /* Show only brightness percentage (actual current brightness) */
        char label[16];
        snprintf(label, sizeof(label), "%d%%", brightness);
        app_indicator_set_label(app_data.indicator, label, "100%");
    } else {
        /* Clear label */
        app_indicator_set_label(app_data.indicator, "", "");
    }
}

/* Callback when tray menu is shown - update menu items */
static void on_indicator_menu_show(GtkWidget *menu, gpointer data)
{
    (void)menu;
    (void)data;
    update_indicator_menu();
}

static void update_indicator_menu(void)
{
    gboolean show_brightness_in_tray = config_get_show_brightness_in_tray(app_data.config);

    /* Get current auto brightness mode */
    AutoBrightnessMode mode = AUTO_BRIGHTNESS_MODE_DISABLED;
    if (app_data.current_monitor) {
        mode = config_get_monitor_auto_brightness_mode(app_data.config,
                                                       monitor_get_config_key(app_data.current_monitor));
    }

    /* Calculate brightness for each mode */
    int schedule_brightness = scheduler_get_current_brightness(app_data.scheduler);
    int sensor_brightness = -1;
    int main_display_brightness = -1;

    if (light_sensor_is_available(app_data.light_sensor) && app_data.current_monitor) {
        /* Use the already-loaded curve for the current monitor */
        double lux = light_sensor_read_lux(app_data.light_sensor);
        if (lux >= 0) {
            sensor_brightness = light_sensor_calculate_brightness(app_data.light_sensor, lux);
        }
    }

    if (laptop_backlight_is_available(app_data.laptop_backlight) && app_data.current_monitor) {
        int laptop_brightness = laptop_backlight_read_brightness(app_data.laptop_backlight);
        if (laptop_brightness >= 0) {
            /* Apply brightness offset to get the actual target brightness */
            int offset = config_get_monitor_brightness_offset(app_data.config,
                                                              monitor_get_config_key(app_data.current_monitor));
            main_display_brightness = laptop_brightness + offset;

            /* Clamp to 0-100 range */
            if (main_display_brightness < 0) main_display_brightness = 0;
            if (main_display_brightness > 100) main_display_brightness = 100;
        }
    }

    /* Update menu items */
    GList *children = gtk_container_get_children(GTK_CONTAINER(app_data.indicator_menu));
    for (GList *iter = children; iter; iter = iter->next) {
        GtkWidget *child = GTK_WIDGET(iter->data);

        if (GTK_IS_MENU_ITEM(child)) {
            const char *label = gtk_menu_item_get_label(GTK_MENU_ITEM(child));

            /* Update Brightness submenu label */
            if (label && strncmp(label, "Brightness", 10) == 0) {
                if (!show_brightness_in_tray && app_data.current_monitor) {
                    int brightness = (int)gtk_range_get_value(GTK_RANGE(app_data.brightness_scale));
                    char new_label[32];
                    snprintf(new_label, sizeof(new_label), "Brightness: %d%%", brightness);
                    gtk_menu_item_set_label(GTK_MENU_ITEM(child), new_label);
                } else {
                    gtk_menu_item_set_label(GTK_MENU_ITEM(child), "Brightness");
                }
            }

            /* Update Auto Brightness items (flat in main menu, no submenu) */
            if (GTK_IS_CHECK_MENU_ITEM(child) && label) {
                char new_label[64];
                gboolean is_active = FALSE;

                if (strncmp(label, "  Time-based", 12) == 0) {
                    is_active = (mode == AUTO_BRIGHTNESS_MODE_TIME_SCHEDULE);
                    if (is_active) {
                        /* When active, show the actual brightness being used (same as tray icon) */
                        int actual_brightness = monitor_get_current_brightness(app_data.current_monitor);
                        if (actual_brightness < 0) {
                            actual_brightness = (int)gtk_range_get_value(GTK_RANGE(app_data.brightness_scale));
                        }
                        snprintf(new_label, sizeof(new_label), "  Time-based schedule (%d%%)", actual_brightness);
                    } else if (schedule_brightness >= 0) {
                        /* When inactive, show preview of what it would set */
                        snprintf(new_label, sizeof(new_label), "  Time-based schedule (%d%%)", schedule_brightness);
                    } else {
                        snprintf(new_label, sizeof(new_label), "  Time-based schedule");
                    }
                } else if (strncmp(label, "  Ambient", 9) == 0) {
                    is_active = (mode == AUTO_BRIGHTNESS_MODE_LIGHT_SENSOR);
                    if (is_active) {
                        /* When active, show the actual brightness being used (same as tray icon) */
                        int actual_brightness = monitor_get_current_brightness(app_data.current_monitor);
                        if (actual_brightness < 0) {
                            actual_brightness = (int)gtk_range_get_value(GTK_RANGE(app_data.brightness_scale));
                        }
                        snprintf(new_label, sizeof(new_label), "  Ambient light sensor (%d%%)", actual_brightness);
                    } else if (sensor_brightness >= 0) {
                        /* When inactive, show preview of what it would set */
                        snprintf(new_label, sizeof(new_label), "  Ambient light sensor (%d%%)", sensor_brightness);
                    } else {
                        snprintf(new_label, sizeof(new_label), "  Ambient light sensor");
                    }
                } else if (strncmp(label, "  Follow", 8) == 0) {
                    is_active = (mode == AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY);
                    if (is_active) {
                        /* When active, show the actual brightness being used (same as tray icon) */
                        int actual_brightness = monitor_get_current_brightness(app_data.current_monitor);
                        if (actual_brightness < 0) {
                            actual_brightness = (int)gtk_range_get_value(GTK_RANGE(app_data.brightness_scale));
                        }
                        snprintf(new_label, sizeof(new_label), "  Follow main display (%d%%)", actual_brightness);
                    } else if (main_display_brightness >= 0) {
                        /* When inactive, show preview of what it would set */
                        snprintf(new_label, sizeof(new_label), "  Follow main display (%d%%)", main_display_brightness);
                    } else {
                        snprintf(new_label, sizeof(new_label), "  Follow main display");
                    }
                } else {
                    continue;
                }

                /* Block signals to prevent triggering the callback */
                g_signal_handlers_block_by_func(child, G_CALLBACK(on_indicator_auto_schedule), NULL);
                g_signal_handlers_block_by_func(child, G_CALLBACK(on_indicator_auto_sensor), NULL);
                g_signal_handlers_block_by_func(child, G_CALLBACK(on_indicator_auto_main_display), NULL);

                gtk_check_menu_item_set_active(GTK_CHECK_MENU_ITEM(child), is_active);

                /* Unblock signals */
                g_signal_handlers_unblock_by_func(child, G_CALLBACK(on_indicator_auto_schedule), NULL);
                g_signal_handlers_unblock_by_func(child, G_CALLBACK(on_indicator_auto_sensor), NULL);
                g_signal_handlers_unblock_by_func(child, G_CALLBACK(on_indicator_auto_main_display), NULL);

                gtk_menu_item_set_label(GTK_MENU_ITEM(child), new_label);
            }
        }
    }
    g_list_free(children);
}

#endif

#if HAVE_LIBUDEV
/* Setup udev monitoring for hardware changes */
static gboolean setup_udev_monitoring(void)
{
    app_data.udev = udev_new();
    if (!app_data.udev) {
        g_warning("Cannot create udev context");
        return FALSE;
    }
    
    app_data.udev_monitor = udev_monitor_new_from_netlink(app_data.udev, "udev");
    if (!app_data.udev_monitor) {
        g_warning("Cannot create udev monitor");
        udev_unref(app_data.udev);
        app_data.udev = NULL;
        return FALSE;
    }
    
    /* Monitor USB and DRM (display) subsystems for relevant hardware changes */
    udev_monitor_filter_add_match_subsystem_devtype(app_data.udev_monitor, "usb", NULL);
    udev_monitor_filter_add_match_subsystem_devtype(app_data.udev_monitor, "drm", NULL);
    udev_monitor_filter_add_match_subsystem_devtype(app_data.udev_monitor, "i2c", NULL);
    
    if (udev_monitor_enable_receiving(app_data.udev_monitor) < 0) {
        g_warning("Cannot enable udev monitor");
        udev_monitor_unref(app_data.udev_monitor);
        udev_unref(app_data.udev);
        app_data.udev_monitor = NULL;
        app_data.udev = NULL;
        return FALSE;
    }
    
    /* Create GIO channel to monitor udev events */
    int fd = udev_monitor_get_fd(app_data.udev_monitor);
    app_data.udev_io_channel = g_io_channel_unix_new(fd);
    
    /* Set up the watch */
    app_data.udev_watch_id = g_io_add_watch(app_data.udev_io_channel, 
                                           G_IO_IN, 
                                           on_udev_event, 
                                           NULL);
    
    app_data.drm_connector_state = read_drm_connector_state();

    g_message("Udev monitoring setup successfully");
    return TRUE;
}

/* Cleanup udev monitoring */
static void cleanup_udev_monitoring(void)
{
    if (app_data.udev_watch_id > 0) {
        g_source_remove(app_data.udev_watch_id);
        app_data.udev_watch_id = 0;
    }
    
    if (app_data.udev_io_channel) {
        g_io_channel_unref(app_data.udev_io_channel);
        app_data.udev_io_channel = NULL;
    }
    
    if (app_data.udev_monitor) {
        udev_monitor_unref(app_data.udev_monitor);
        app_data.udev_monitor = NULL;
    }
    
    if (app_data.udev) {
        udev_unref(app_data.udev);
        app_data.udev = NULL;
    }
}

/* Handle udev events */
static gboolean on_udev_event(GIOChannel *channel, GIOCondition condition, gpointer data)
{
    (void)channel; (void)data;
    
    if (condition & G_IO_IN) {
        struct udev_device *device = udev_monitor_receive_device(app_data.udev_monitor);
        if (device) {
            const char *action = udev_device_get_action(device);
            const char *subsystem = udev_device_get_subsystem(device);
            /* const char *devtype = udev_device_get_devtype(device); */ /* Not currently used */
            
            /* A monitor plugged straight into the laptop only produces a DRM "change"
             * event. Re-detect when a connector's status actually changed. */
            if (action && strcmp(action, "change") == 0 && subsystem && strcmp(subsystem, "drm") == 0) {
                char *state = read_drm_connector_state();
                if (g_strcmp0(state, app_data.drm_connector_state) != 0) {
                    g_message("Display connector status changed, will refresh monitors in %d seconds",
                              UDEV_DEBOUNCE_ADD_SECONDS);
                    g_free(app_data.drm_connector_state);
                    app_data.drm_connector_state = state;
                    if (app_data.recheck_timer_id > 0) {
                        g_source_remove(app_data.recheck_timer_id);
                    }
                    app_data.recheck_timer_id = g_timeout_add_seconds(UDEV_DEBOUNCE_ADD_SECONDS,
                                                                       recheck_monitors_immediately, NULL);
                } else {
                    g_free(state);
                }
            }

            /* Check for device addition/removal events that might affect display hardware */
            if (action && (strcmp(action, "add") == 0 || strcmp(action, "remove") == 0)) {
                gboolean should_check_monitors = FALSE;
                
                if (subsystem && strcmp(subsystem, "drm") == 0) {
                    /* DRM device added/removed - could be display hardware */
                    should_check_monitors = TRUE;
                    g_message("DRM device %s, checking monitor status", action);
                } else if (subsystem && strcmp(subsystem, "usb") == 0) {
                    /* USB device added/removed - could be USB-C/Thunderbolt display */
                    should_check_monitors = TRUE;
                    g_message("USB device %s, checking monitor status", action);
                } else if (subsystem && strcmp(subsystem, "i2c") == 0) {
                    /* I2C device added/removed - DDC/CI uses I2C */
                    should_check_monitors = TRUE;
                    g_message("I2C device %s, checking monitor status", action);
                }
                
                if (should_check_monitors) {
                    /* Debounce udev events: cancel any existing timers to prevent rapid
                     * plug/unplug sequences from triggering multiple monitor refreshes */
                    if (app_data.monitor_retry_timer > 0) {
                        g_source_remove(app_data.monitor_retry_timer);
                        app_data.monitor_retry_timer = 0;
                    }

                    if (strcmp(action, "add") == 0) {
                        /* Device added - trigger monitor refresh to pick up newly connected displays */
                        /* Use longer debounce to allow DDC/CI hardware to fully stabilize */
                        if (app_data.recheck_timer_id > 0) {
                            g_source_remove(app_data.recheck_timer_id);
                        }
                        app_data.recheck_timer_id = g_timeout_add_seconds(UDEV_DEBOUNCE_ADD_SECONDS, recheck_monitors_immediately, NULL);
                        g_message("Hardware added, will refresh monitors in %d seconds to allow DDC/CI to stabilize", UDEV_DEBOUNCE_ADD_SECONDS);
                    } else if (strcmp(action, "remove") == 0) {
                        /* Device removed - re-check to see if our monitor was disconnected */
                        /* Use shorter debounce for removals */
                        if (app_data.recheck_timer_id > 0) {
                            g_source_remove(app_data.recheck_timer_id);
                        }
                        app_data.recheck_timer_id = g_timeout_add_seconds(UDEV_DEBOUNCE_REMOVE_SECONDS, recheck_monitors_immediately, NULL);
                        g_message("Hardware removed, will re-check monitor status in %d seconds", UDEV_DEBOUNCE_REMOVE_SECONDS);
                    }
                }
            }
            
            udev_device_unref(device);
        }
    }
    
    return TRUE; /* Keep the watch active */
}
#endif /* HAVE_LIBUDEV */

/* Setup inotify monitoring for laptop backlight changes */
static gboolean setup_laptop_backlight_monitoring(void)
{
    /* Initialize fields */
    app_data.laptop_backlight_inotify_fd = -1;
    app_data.laptop_backlight_watch_fd = -1;
    app_data.laptop_backlight_io_channel = NULL;
    app_data.laptop_backlight_watch_id = 0;
    app_data.last_laptop_brightness = -1;

    /* Only setup monitoring if laptop backlight is available */
    if (!laptop_backlight_is_available(app_data.laptop_backlight)) {
        return FALSE;
    }

    /* Get the backlight device path */
    const char *device_path = laptop_backlight_get_device_path(app_data.laptop_backlight);
    if (!device_path) {
        g_warning("Cannot get laptop backlight device path");
        return FALSE;
    }

    /* Build the path to the brightness file */
    char brightness_file[512];
    snprintf(brightness_file, sizeof(brightness_file), "%s/brightness", device_path);

    /* Create inotify instance */
    app_data.laptop_backlight_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (app_data.laptop_backlight_inotify_fd < 0) {
        g_warning("Failed to create inotify instance for laptop backlight: %s", strerror(errno));
        return FALSE;
    }

    /* Watch the brightness file for modifications */
    app_data.laptop_backlight_watch_fd = inotify_add_watch(app_data.laptop_backlight_inotify_fd,
                                                            brightness_file,
                                                            IN_MODIFY);
    if (app_data.laptop_backlight_watch_fd < 0) {
        g_warning("Failed to watch laptop backlight file %s: %s", brightness_file, strerror(errno));
        close(app_data.laptop_backlight_inotify_fd);
        app_data.laptop_backlight_inotify_fd = -1;
        return FALSE;
    }

    /* Create GIO channel for inotify events */
    app_data.laptop_backlight_io_channel = g_io_channel_unix_new(app_data.laptop_backlight_inotify_fd);
    g_io_channel_set_encoding(app_data.laptop_backlight_io_channel, NULL, NULL);
    g_io_channel_set_buffered(app_data.laptop_backlight_io_channel, FALSE);

    /* Setup watch for inotify events */
    app_data.laptop_backlight_watch_id = g_io_add_watch(app_data.laptop_backlight_io_channel,
                                                        G_IO_IN,
                                                        on_laptop_backlight_change,
                                                        NULL);

    /* Initialize last known brightness */
    app_data.last_laptop_brightness = laptop_backlight_read_brightness(app_data.laptop_backlight);

    g_message("Laptop backlight monitoring setup successfully (using inotify)");
    return TRUE;
}

/* Cleanup laptop backlight monitoring */
static void cleanup_laptop_backlight_monitoring(void)
{
    if (app_data.laptop_backlight_watch_id > 0) {
        g_source_remove(app_data.laptop_backlight_watch_id);
        app_data.laptop_backlight_watch_id = 0;
    }

    if (app_data.laptop_backlight_io_channel) {
        g_io_channel_unref(app_data.laptop_backlight_io_channel);
        app_data.laptop_backlight_io_channel = NULL;
    }

    if (app_data.laptop_backlight_watch_fd >= 0) {
        inotify_rm_watch(app_data.laptop_backlight_inotify_fd, app_data.laptop_backlight_watch_fd);
        app_data.laptop_backlight_watch_fd = -1;
    }

    if (app_data.laptop_backlight_inotify_fd >= 0) {
        close(app_data.laptop_backlight_inotify_fd);
        app_data.laptop_backlight_inotify_fd = -1;
    }
}

/* Handle laptop backlight change events */
static gboolean on_laptop_backlight_change(GIOChannel *channel, GIOCondition condition, gpointer data)
{
    (void)channel;
    (void)data;

    if (!(condition & G_IO_IN)) {
        return TRUE;
    }

    /* Read and discard inotify events */
    char buffer[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    ssize_t len = read(app_data.laptop_backlight_inotify_fd, buffer, sizeof(buffer));

    if (len < 0 && errno != EAGAIN) {
        g_warning("Error reading inotify events: %s", strerror(errno));
        return TRUE;
    }

    /* Read the current laptop brightness */
    int current_brightness = laptop_backlight_read_brightness(app_data.laptop_backlight);
    if (current_brightness < 0) {
        return TRUE;
    }

    /* Check if brightness has actually changed */
    if (current_brightness == app_data.last_laptop_brightness) {
        return TRUE;  /* No change, ignore */
    }

    app_data.last_laptop_brightness = current_brightness;
    g_message("Laptop brightness changed to %d%%", current_brightness);

    /* Update all monitors that are in laptop display mode */
    /* Note: app_data.monitors only contains controllable monitors (filtered during detection) */
    if (app_data.monitors) {
        for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
            Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
            AutoBrightnessMode mode = config_get_monitor_auto_brightness_mode(app_data.config,
                                                                              monitor_get_config_key(monitor));

            if (mode == AUTO_BRIGHTNESS_MODE_LAPTOP_DISPLAY) {
                /* Apply brightness offset */
                int offset = config_get_monitor_brightness_offset(app_data.config,
                                                                  monitor_get_config_key(monitor));
                int target_brightness = current_brightness + offset;

                /* Clamp to 0-100 range */
                if (target_brightness < 0) target_brightness = 0;
                if (target_brightness > 100) target_brightness = 100;

                /* Use gradual transition instead of direct DDC command.
                 * When laptop brightness oscillates rapidly during idle/dim events,
                 * direct DDC calls per inotify event can overwhelm the DDC/AUX channel.
                 * The transition timer applies at most one DDC command per tick and
                 * naturally tracks the latest target if it changes mid-transition. */
                monitor_set_target_brightness(monitor, target_brightness);

                g_message("Laptop brightness %d%% + offset %d%% -> target %d%% (gradual transition)",
                         current_brightness, offset, target_brightness);
            }
        }
    }

    return TRUE;  /* Keep the watch active */
}

/* Suspend preparation handler */
static void on_suspend_prepare(gpointer data)
{
    (void)data;  /* Unused parameter */
    
    if (!app_data.power_manager || !app_data.monitors) {
        return;
    }
    
    g_message("Preparing for system suspend...");
    
    /* Save current brightness state for all monitors */
    GList *all_monitors = NULL;
    if (app_data.monitors) {
        for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
            Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
            if (monitor) {
                all_monitors = g_list_append(all_monitors, monitor);
            }
        }
    }
    
    power_manager_save_brightness_state(app_data.power_manager, all_monitors);
    
    /* Mark system as suspended */
    app_data.power_manager->system_suspended = TRUE;
    
    if (all_monitors) {
        g_list_free(all_monitors);
    }
    
    g_message("Suspend preparation complete");
}

/* Called 5 seconds after resume to restore DDC brightness once monitors are stable */
static gboolean post_resume_restore_brightness(gpointer data)
{
    (void)data;

    if (!app_data.power_manager || app_data.power_manager->system_suspended) {
        return G_SOURCE_REMOVE;
    }

    if (!session_is_active()) {
        g_message("Session is not in the foreground, skipping post-resume brightness restore");
        return G_SOURCE_REMOVE;
    }

    GList *all_monitors = NULL;
    if (app_data.monitors) {
        for (int i = 0; i < monitor_list_get_count(app_data.monitors); i++) {
            Monitor *monitor = monitor_list_get_monitor(app_data.monitors, i);
            if (monitor) all_monitors = g_list_append(all_monitors, monitor);
        }
    }

    if (all_monitors) {
        power_manager_restore_brightness_state(app_data.power_manager, all_monitors);
        g_list_free(all_monitors);

        if (app_data.current_monitor) {
            int brightness = monitor_get_current_brightness(app_data.current_monitor);
            if (brightness >= 0) {
                app_data.updating_from_auto = TRUE;
                gtk_range_set_value(GTK_RANGE(app_data.brightness_scale), brightness);
                app_data.updating_from_auto = FALSE;
                update_brightness_display();
            }
        }
        g_message("Post-resume brightness restore complete");
    }

    return G_SOURCE_REMOVE;
}

/* Resume recovery handler — called from power_manager on PrepareForSleep(false) */
static void on_resume_complete(gpointer data)
{
    (void)data;

    if (!app_data.power_manager) return;

    g_message("System resume detected, re-detecting monitors...");

    /* system_suspended is already cleared by power_manager before this callback */

    /* Reset retry state so load_monitors() starts a fresh retry sequence.
     * Without this, a lingering non-zero monitor_retry_attempt from a previous
     * startup or resume cycle suppresses the 30-s/60-s/90-s retries that are
     * needed while the sleep hook recovers the DP link (can take up to ~50 s). */
    if (app_data.monitor_retry_timer > 0) {
        g_source_remove(app_data.monitor_retry_timer);
        app_data.monitor_retry_timer = 0;
    }
    app_data.monitor_retry_attempt = 0;

    /* Kick off monitor detection immediately; the retry timer handles the case
     * where the hardware (UCSI / DP link) isn't ready yet. */
    load_monitors();

    /* Restore DDC brightness asynchronously after a short delay so we don't
     * block the main loop and give the DP link time to train. */
    g_timeout_add_seconds(5, post_resume_restore_brightness, NULL);
}