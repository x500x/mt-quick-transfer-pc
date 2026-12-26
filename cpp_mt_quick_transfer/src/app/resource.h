#pragma once

#define IDI_APPICON           101

// Tray & command IDs
#define WM_APP_TRAY           (WM_APP + 10)
#define WM_APP_PEERS_UPDATED  (WM_APP + 11)
#define WM_APP_IPC_SEND       (WM_APP + 12)
#define WM_APP_IPC_SHOW_MAIN  (WM_APP + 13)
#define WM_APP_IPC_SHOW_DROP  (WM_APP + 14)
#define WM_APP_IPC_RESCAN     (WM_APP + 15)
#define WM_APP_RECV_OFFER     (WM_APP + 16)
#define WM_APP_RECV_DONE      (WM_APP + 17)
#define WM_APP_SEND_PROGRESS  (WM_APP + 18)
#define WM_APP_SEND_STAGE     (WM_APP + 19)
#define WM_APP_SEND_WAITING   (WM_APP + 20)
#define WM_APP_SEND_DONE      (WM_APP + 21)

#define IDM_TRAY_OPEN         40001
#define IDM_TRAY_DROPWIN      40002
#define IDM_TRAY_RESCAN       40003
#define IDM_TRAY_RECV         40004
#define IDM_TRAY_SHELL        40005
#define IDM_TRAY_EXIT         40006
#define IDM_TRAY_TAKEOVER     40007
#define IDM_TRAY_SETTINGS     40008
#define IDM_TRAY_OPEN_SAVEDIR 40009
#define IDM_TRAY_SHOW_QR            40010
#define IDM_TRAY_AUTOSTART          40011
#define IDM_TRAY_CONFLICT_RENAME    40012
#define IDM_TRAY_CONFLICT_OVERWRITE 40013
#define IDM_TRAY_CONFLICT_SKIP      40014
#define IDM_TRAY_PEER_BASE          40300

#define IDM_QR_SCREEN         40101
#define IDM_QR_WEBCAM         40102
#define IDM_QR_CLIPBOARD      40103
#define IDM_QR_FILE           40104
#define IDM_QR_TEXT           40105

#define IDM_RECV_SHOW_QR      40151
#define IDM_RECV_OPEN_DIR     40152
#define IDM_RECV_SETTINGS     40153
#define IDM_RECV_TOGGLE       40154

#define IDM_PEER_SEND_QUEUED  40201
#define IDM_PEER_SEND_FILES   40202
#define IDM_PEER_SEND_FOLDER  40203
#define IDM_PEER_SEND_TEXT    40204
#define IDM_PEER_SET_DEFAULT  40205
#define IDM_PEER_COPY_ADDR    40206
#define IDM_PEER_WHITELIST    40207
