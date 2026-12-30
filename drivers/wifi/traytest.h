/*
 * Offline real-Explorer tray & picker self-test for Glass7 (NT 6.0-6.3 x64):
 * G7WIFI.EXE /traytest.
 *
 * Uses only standard public Win32 and Shell_NotifyIconA APIs (no cross-process
 * memory access, no Explorer internal manipulation, no bridge/radio/network
 * access, no fake data, no credentials, no snapshots).
 */
#ifndef GLASS7_WIFI_TRAYTEST_H
#define GLASS7_WIFI_TRAYTEST_H

/* Exit codes: 0 = pass, 1..63 = distinct failure codes */
#define G7_TRAYTEST_OK                        0
#define G7_TRAYTEST_ERR_STARTUP               1
#define G7_TRAYTEST_ERR_ARGS                  2
#define G7_TRAYTEST_ERR_MUTEX_CREATE          3
#define G7_TRAYTEST_ERR_ALREADY_RUNNING       4
#define G7_TRAYTEST_ERR_REGISTER_CLASS        5
#define G7_TRAYTEST_ERR_CREATE_WINDOW         6
#define G7_TRAYTEST_ERR_CHILD_CONTROLS        7

#define G7_TRAYTEST_ERR_NO_SHELL_TRAY         10
#define G7_TRAYTEST_ERR_NO_TRAY_NOTIFY        11
#define G7_TRAYTEST_ERR_VISIBLE_BEFORE_ADD    12

#define G7_TRAYTEST_ERR_CREATE_ICON_INIT      20
#define G7_TRAYTEST_ERR_NIM_ADD_FAILED        21
#define G7_TRAYTEST_ERR_TRAY_ACK_ADD          22
#define G7_TRAYTEST_ERR_VISIBLE_AFTER_ADD     23

#define G7_TRAYTEST_ERR_ACTIVATE_POST         30
#define G7_TRAYTEST_ERR_ACTIVATE_TIMEOUT      31
#define G7_TRAYTEST_ERR_PICKER_NOT_VISIBLE    32
#define G7_TRAYTEST_ERR_PICKER_ICONIC         33
#define G7_TRAYTEST_ERR_PICKER_GEOMETRY       34
#define G7_TRAYTEST_ERR_CONTROLS_NOT_VISIBLE  35
#define G7_TRAYTEST_ERR_OFFLINE_INVARIANTS    36
#define G7_TRAYTEST_ERR_INITIAL_STATUS        37

#define G7_TRAYTEST_ERR_CREATE_ICON_OFF       40
#define G7_TRAYTEST_ERR_NIM_MODIFY_FAILED     41
#define G7_TRAYTEST_ERR_STATUS_UPDATE         42
#define G7_TRAYTEST_ERR_HINT_UPDATE           43
#define G7_TRAYTEST_ERR_RESIZE_LAYOUT         44
#define G7_TRAYTEST_ERR_OFFLINE_AFTER_UPDATE  45

#define G7_TRAYTEST_ERR_CLOSE_DESTROYED       50
#define G7_TRAYTEST_ERR_CLOSE_STILL_VISIBLE   51
#define G7_TRAYTEST_ERR_ICON_LOST_CLOSE       52

#define G7_TRAYTEST_ERR_DESTROY_FAILED        60
#define G7_TRAYTEST_ERR_QUIT_TIMEOUT          61
#define G7_TRAYTEST_ERR_NIM_DELETE_FAILED     62
#define G7_TRAYTEST_ERR_ICON_STILL_PRESENT    63

/* Honest offline strings (zero fake networks, RSSI, addresses, or credentials) */
#define G7_TRAYTEST_STATUS_INIT_BODY    "Offline tray check: radio disabled."
#define G7_TRAYTEST_STATUS_INIT_FULL    "Status: Offline tray check: radio disabled."
#define G7_TRAYTEST_STATUS_UPDATED_BODY "Offline tray check: picker updated (radio disabled)."
#define G7_TRAYTEST_STATUS_UPDATED_FULL "Status: Offline tray check: picker updated (radio disabled)."
#define G7_TRAYTEST_HINT_UPDATED        "Offline tray check: no radio or bridge access."
#define G7_TRAYTEST_DHCP_OFFLINE        "DHCP: Offline tray check (network inspection disabled)"

typedef struct {
    int  close_cmd_id;
    int  (*create_picker)(HWND *out_hwnd);
    int  (*verify_controls_created)(void);
    int  (*verify_controls_visible)(void);
    int  (*verify_offline_invariants)(void);
    void (*get_status_text)(char *buf, int cap);
    void (*get_hint_text)(char *buf, int cap);
    void (*apply_picker_update)(void);
    HWND (*get_close_button)(void);
    int  (*icon_activated)(void);
    void (*reset_icon_activated)(void);
    int  (*window_destroyed)(void);
} TrayTestHooks;

int traytest_run(const TrayTestHooks *hooks);

#endif /* GLASS7_WIFI_TRAYTEST_H */
