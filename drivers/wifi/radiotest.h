/*
 * Supervised live-radio picker self-test for Glass7 (NT 6.0-6.3 x64):
 * G7WIFI.EXE /radiotest.
 *
 * Freestanding C99 module compiled into both G7WIFI.EXE and e2e_host_test.
 * Makes zero credential changes, never sends OP_JOIN or OP_DISCONNECT, never
 * reads profiles/files/registry, never logs SSIDs/passphrases/addresses, and
 * exits with a small diagnostic code in 0..66.
 */
#ifndef GLASS7_WIFI_RADIOTEST_H
#define GLASS7_WIFI_RADIOTEST_H

#include "wifi_logic.h"

#define G7_RADIOTEST_OK                          0
#define G7_RADIOTEST_ERR_STARTUP                 1
#define G7_RADIOTEST_ERR_ARGS                    2
#define G7_RADIOTEST_ERR_MUTEX_CREATE            3
#define G7_RADIOTEST_ERR_ALREADY_RUNNING         4
#define G7_RADIOTEST_ERR_REGISTER_CLASS          5
#define G7_RADIOTEST_ERR_CREATE_WINDOW           6
#define G7_RADIOTEST_ERR_CHILD_CONTROLS          7

#define G7_RADIOTEST_ERR_NO_SHELL_TRAY           10
#define G7_RADIOTEST_ERR_NO_TRAY_NOTIFY          11
#define G7_RADIOTEST_ERR_VISIBLE_BEFORE_ADD      12
#define G7_RADIOTEST_ERR_BRIDGE_NO_DRIVER        13
#define G7_RADIOTEST_ERR_BRIDGE_IN_USE           14
#define G7_RADIOTEST_ERR_BRIDGE_ACCESS_DENIED    15
#define G7_RADIOTEST_ERR_BRIDGE_UNAVAILABLE      16
#define G7_RADIOTEST_ERR_BRIDGE_IO               17

#define G7_RADIOTEST_ERR_CREATE_ICON_INIT        20
#define G7_RADIOTEST_ERR_NIM_ADD_FAILED          21
#define G7_RADIOTEST_ERR_TRAY_ACK_ADD            22
#define G7_RADIOTEST_ERR_STATUS_SEND             23
#define G7_RADIOTEST_ERR_STATUS_TIMEOUT          24
#define G7_RADIOTEST_ERR_STATUS_IO               25
#define G7_RADIOTEST_ERR_RADIO_OFFLINE           26
#define G7_RADIOTEST_ERR_NOT_CONNECTED           27
#define G7_RADIOTEST_ERR_NOT_AUTHENTICATED       28
#define G7_RADIOTEST_ERR_PRE_TRAY_BARS           29

#define G7_RADIOTEST_ERR_ACTIVATE_POST           30
#define G7_RADIOTEST_ERR_ACTIVATE_TIMEOUT        31
#define G7_RADIOTEST_ERR_PICKER_NOT_VISIBLE      32
#define G7_RADIOTEST_ERR_PICKER_ICONIC           33
#define G7_RADIOTEST_ERR_PICKER_GEOMETRY         34
#define G7_RADIOTEST_ERR_CONTROLS_NOT_VISIBLE    35
#define G7_RADIOTEST_ERR_PRE_UI_INVARIANTS       36

#define G7_RADIOTEST_ERR_SCAN_ASSOC_UNSUPPORTED  40
#define G7_RADIOTEST_ERR_SCAN_IOCTL_FAILED_ASSOC 41
#define G7_RADIOTEST_ERR_SCAN_ABORTED_ASSOC      42
#define G7_RADIOTEST_ERR_SCAN_TIMEOUT_ASSOC      43
#define G7_RADIOTEST_ERR_SCAN_FAILED_ASSOC       44
#define G7_RADIOTEST_ERR_SCAN_SEND_OR_TRANSPORT  45
#define G7_RADIOTEST_ERR_SCAN_DISRUPTED          46
#define G7_RADIOTEST_ERR_POST_STATUS_FAILED      47
#define G7_RADIOTEST_ERR_SCAN_INVALID_GEN        48
#define G7_RADIOTEST_ERR_SCAN_EMPTY              49

#define G7_RADIOTEST_ERR_LIST_SYNC               50
#define G7_RADIOTEST_ERR_CURRENT_NET_NOT_IN_LIST 51
#define G7_RADIOTEST_ERR_LIST_SELECT_FAILED      52
#define G7_RADIOTEST_ERR_POST_UI_INVARIANTS      53
#define G7_RADIOTEST_ERR_POST_TRAY_BARS          54
#define G7_RADIOTEST_ERR_MUTATION_GUARD          55

#define G7_RADIOTEST_ERR_CLOSE_DESTROYED         60
#define G7_RADIOTEST_ERR_CLOSE_STILL_VISIBLE     61
#define G7_RADIOTEST_ERR_ICON_LOST_CLOSE         62
#define G7_RADIOTEST_ERR_DESTROY_FAILED          63
#define G7_RADIOTEST_ERR_QUIT_TIMEOUT            64
#define G7_RADIOTEST_ERR_NIM_DELETE_FAILED       65
#define G7_RADIOTEST_ERR_ICON_STILL_PRESENT      66

typedef struct {
    unsigned int (*now_ms)(void);
    void (*sleep_ms)(unsigned int ms);
    void (*pump_once)(int *saw_quit);

    int (*check_explorer)(void);

    int (*create_picker)(void);
    int (*verify_controls_created)(void);
    int (*verify_controls_visible)(void);
    int (*is_window_alive)(void);
    int (*is_window_visible)(void);
    int (*is_window_iconic)(void);
    int (*verify_picker_geometry)(void);

    void (*tray_start)(void);
    int (*tray_is_present)(void);
    int (*tray_has_icon)(int level);
    int (*tray_icon_matches)(int level);
    int (*tray_current_level)(void);
    int (*tray_current_dbm)(void);
    int (*tray_add_count)(void);
    int (*tray_modify_count)(void);
    int (*tray_available)(void);
    int (*tray_last_delete_ok)(void);
    void (*tray_current_tip)(char *buf, int cap);
    void (*tray_stop)(void);
    int (*tray_probe_after_delete)(void);

    int (*bridge_open)(void);
    int (*bridge_last_error)(void);
    void (*bridge_close)(void);
    int (*start_initial_status)(void);
    int (*start_status)(void);
    int (*start_scan)(void);
    int (*active_op)(void);
    int (*last_poll_res)(void);
    void (*get_last_scan_status)(char *buf, int cap);
    const WifiController *(*ctrl)(void);
    int (*wifi_bars_for_dbm)(int dbm);

    int (*post_tray_activate)(void);
    int (*icon_activated)(void);
    void (*reset_icon_activated)(void);
    void (*repaint_picker)(void);
    int (*verify_pre_scan_ui)(void);
    int (*list_count)(void);
    int (*select_list_row)(int index, const char *expected_ssid);
    int (*verify_post_select_ui)(int expected_index);
    int (*mutation_attempts)(void);

    void (*click_close)(void);
    void (*destroy_picker)(void);
    int (*window_destroyed)(void);
} RadioTestHooks;

int radiotest_run(const RadioTestHooks *hooks);

#endif /* GLASS7_WIFI_RADIOTEST_H */
