/* The host side of the guest's Bluetooth controller (devices/bt_hci.h):
   an Objective-C CoreBluetooth bridge, app target only. */
#ifndef HENGE_BT_H
#define HENGE_BT_H

/* Hand the running Mac's Bluetooth controller to the host radio: the
   guest's LE advertising and scanning then go through this iPhone/iPad's
   CoreBluetooth. Call after a successful boot/resume, and only when the
   user has Bluetooth enabled in Settings. No-op when there is no
   controller (HV_NO_BT=1) or no Mac running. The first call creates the
   CoreBluetooth managers, which is also when iOS shows the Bluetooth
   permission prompt. */
void henge_bt_attach(void);
/* Stop the host radio and clear the transport (e.g. when the Mac stops). */
void henge_bt_detach(void);
/* One line for Settings: what the bridge can see right now. Never NULL. */
const char *henge_bt_status(void);

#endif
