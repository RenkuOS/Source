#ifndef _BLUETOOTH_SERVER_PRIVATE_H
#define _BLUETOOTH_SERVER_PRIVATE_H


#define BLUETOOTH_SIGNATURE "application/x-vnd.Haiku-bluetooth_server"
#define BLUETOOTH_APP_SIGNATURE "application/x-vnd.Haiku-BluetoothPrefs"

/* Kit Comunication */
// Watching
#define BT_START_WATCHING_CONNECTIONS               'wtST'
#define BT_STOP_WATCHING_CONNECTIONS                'wtSP'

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
#define BT_MSG_GET_CONNECTED_DEVICES    'gtCD'
	// what the server knows of one device ("address"): name, class, state,
	// encryption, pairing, service classes, battery
#define BT_MSG_GET_DEVICE_INFO          'gtDI'
	// to the Bluetooth preferences: show the device of "address", or do
	// "action" with it ("audio output")
#define BT_MSG_SHOW_DEVICE              'shDv'
	// replies with "name" (string), "class_of_device" (3 bytes), "address"
	// (string) and "battery" (int32 percent, -1 unknown) for every connected
	// device

// A bond was made, changed or removed: sent with SendNotices() to whoever
// watches the server for it (BHandler::StartWatching()), with "adapter" and
// "address" (B_RAW_TYPE, bdaddr_t) and "change" (int32: 0 made, 1 changed,
// 2 removed, 3 the bonds of "adapter" were read, no "address")
#define BT_NOTICE_BONDS_CHANGED         'btBC'
	// the bonded devices of every controller, without their keys: a
	// "device" message for each, with "address" (B_RAW_TYPE, bdaddr_t),
	// "name", "class" (3 bytes) and "service class" (uint16, each)
#define BT_MSG_GET_BONDED_DEVICES       'btgB'


#endif
