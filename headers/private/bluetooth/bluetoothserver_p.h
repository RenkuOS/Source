#ifndef _BLUETOOTH_SERVER_PRIVATE_H
#define _BLUETOOTH_SERVER_PRIVATE_H


#define BLUETOOTH_SIGNATURE "application/x-vnd.Haiku-bluetooth_server"
#define BLUETOOTH_APP_SIGNATURE "application/x-vnd.Haiku-BluetoothPrefs"

/* Kit Comunication */
// Watching
#define BT_START_WATCHING_CONNECTIONS               'wtST'
#define BT_STOP_WATCHING_CONNECTIONS                'wtSP'
// Bluetooth Low Energy: the LE Meta events of the controllers, as
// BT_MSG_LE_EVENT with "hci_id" (int32) and "event" (the whole event, header
// first), to the "messenger" given; dropped when it is not read in time
#define BT_START_WATCHING_LE                        'wtLS'
#define BT_STOP_WATCHING_LE                         'wtLP'
#define BT_MSG_LE_EVENT                             'btLE'
// LE pairing, asked by the user (bt_le_probe -p, later the preferences):
// connects to "address" (bdaddr_t) of "address_type" (0 public, 1 random)
// on "hci_id", pairs (Secure Connections Just Works is accepted, as the
// user asked; a number to compare or a passkey is shown), bonds, sets up
// HID over GATT and keeps the link. Legacy pairing only with
// "allow_legacy" (bool), and its Just Works only after the user agrees
// again. The request is answered at once with "status"; what follows goes
// to the "listener" messenger:
// BT_MSG_LE_PAIR_PROGRESS ("stage" int32, and "passkey" int32 when the
// device is to type one), BT_MSG_LE_PAIR_RESULT ("status", "detail",
// "pairing_response" (raw, 7 bytes), "method" int32, "secure_connections",
// "authenticated", "bonded", "hid" (the status of HID over GATT)), then
// for "report_seconds" (int32) every input report as BT_MSG_LE_HID_REPORT
// ("report_id" uint8, "report" raw). A device that is connected and served
// already is left alone: "status" B_BUSY, and "bonded" when it is paired
#define BT_MSG_LE_PAIR                              'lePR'
#define BT_MSG_LE_PAIR_PROGRESS                     'lePG'
#define BT_MSG_LE_PAIR_RESULT                       'lePD'
#define BT_MSG_LE_HID_REPORT                        'leHR'

// LocalDevice
#define BT_MSG_COUNT_LOCAL_DEVICES		'btCd'
#define BT_MSG_ACQUIRE_LOCAL_DEVICE     'btAd'
#define BT_MSG_HANDLE_SIMPLE_REQUEST    'btsR'
#define BT_MSG_ADD_DEVICE               'btDD'
#define BT_MSG_REMOVE_DEVICE            'btrD'
#define BT_MSG_GET_PROPERTY             'btgP'
#define BT_MSG_GET_REMOTE_DEVICES       'btgD'
#define BT_MSG_NEW_REMOTE_DEVICE        'btnD'

// Discovery
#define BT_MSG_INQUIRY_STARTED          'IqSt'
#define BT_MSG_INQUIRY_COMPLETED        'IqCM'
#define BT_MSG_INQUIRY_TERMINATED       'IqTR'
#define BT_MSG_INQUIRY_ERROR            'IqER'
#define BT_MSG_INQUIRY_DEVICE           'IqDE'

// Pairing
#define BT_MSG_CONN_FAILED              'CnFL'
#define BT_MSG_CONN_COMPLETED           'CnCM'
#define BT_MSG_DISCONN_COMPLETED        'DcCM'

#define BT_REQ_CREATE_CONN              'rdCN'
#define BT_REQ_CANCEL_CONN              'rdCC'
#define BT_REQ_DISCONNECT               'rdDC'
#define BT_REQ_REMOVE_DEVICE            'rdRD'

#define BT_REQ_CONN_STATE               'rdCS'
#define BT_MSG_CONNECT_PAIRED_DEVICE    'btCP'
	// "bdaddr" (bdaddr_t): connects that paired device when it is not; for
	// clients that need a link to it, as L2CAP does not set one up
#define BT_MSG_GET_CONNECTED_DEVICES    'gtCD'
	// replies with "name" (string), "class_of_device" (3 bytes), "address"
	// (string) and "battery" (int32 percent, -1 unknown) for every connected
	// device


#endif
