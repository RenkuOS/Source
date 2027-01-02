/*
 * Copyright 2011-2019, Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Augustin Cavalier <waddlesplash>
 *		Michael Lotz <mmlr@mlotz.ch>
 *		Jian Chiang <j.jian.chiang@gmail.com>
 *		Jérôme Duval <jerome.duval@gmail.com>
 */
#ifndef XHCI_H
#define XHCI_H


#include <util/AutoLock.h>
#include <util/DoublyLinkedList.h>

#include "usb_private.h"
#include "xhci_hardware.h"


struct pci_info;
struct pci_device_module_info;
struct pci_device;
struct xhci_td;
struct xhci_device;
struct xhci_endpoint;
class XHCIRootHub;


/* The endpoint ring needs space for 2 TRBs per transfer
 * (one for the link TRB, and one for the Event Data TRB). */
#define XHCI_ENDPOINT_RING_SIZE	(XHCI_MAX_TRANSFERS * 2)
// Some controllers (e.g. the VIA VL805 on the Raspberry Pi 4) prefetch and
// cache TRBs past the end of a ring or TD, including past Link TRBs. For
// those, XHCI::fTrbPad is set to this many unused (zeroed) TRBs kept after
// every TRB array, so that prefetched TRBs are never ones we write later.
// Other controllers don't get any padding.
#define XHCI_TRB_PREFETCH_PAD	32

// Maximum number of deferred endpoint recovery requests queued at once.
#define XHCI_MAX_RECOVERY_REQUESTS	32

// How many transfers in a row may halt an endpoint with an error other than
// a stall and have it reset at once; after that, only when the last reset
// is XHCI_HALT_RECOVERY_INTERVAL ago. See _MayRecoverHaltedEndpoint().
#define XHCI_MAX_HALT_RECOVERIES	3
#define XHCI_HALT_RECOVERY_INTERVAL	50000


struct xhci_td : public DoublyLinkedListLinkImpl<xhci_td> {
	xhci_trb*	trbs;
	phys_addr_t	trb_addr;
	uint32		trb_count;
	uint32		trb_used;

	void**		buffers;
	phys_addr_t* buffer_addrs;
	size_t		buffer_size;
	uint32		buffer_count;

	Transfer*	transfer;
	uint8		trb_completion_code;
	int32		td_transferred;
	int32		trb_left;
};


struct xhci_endpoint {
	mutex 			lock;
	mutex			resyncLock;
		// Held across the commands that re-sync the ring with the controller,
		// while "lock" is dropped. Taken before "lock".
	bool			resyncing;
		// guarded by lock: new TDs are linked, but not started

	xhci_device*	device;
	uint8			id;
	uint8			status;

	uint16			max_burst_payload;

	DoublyLinkedList<xhci_td> td_list;
	uint8			used;
	uint8			next;

	xhci_trb*		trbs; // [XHCI_ENDPOINT_RING_SIZE]
	phys_addr_t 	trb_addr;

	// Bay Trail stale-TRB quirk state (see XHCI::_HandleUnmatchedTransfer).
	// Cleared along with the rest of the endpoint when the pipe is removed.
	bool			quarantined;
	bool			tearingDown;	// guarded by XHCI::fRecoveryLock
	bool			recoveryAttempted;
	bigtime_t		firstFailTime;
	bigtime_t		failureWindowStart;
	phys_addr_t		lastFailedTrb;
	uint32			failureCount;
	uint32			validationCount;

	// Transfers in a row that halted on a transaction error or babble, and
	// when the last of them was reset; finisher thread only.
	uint8			halt_errors;
	bigtime_t		last_halt_recovery;
};


struct xhci_device {
	uint8 slot;
	uint8 address;
	uint8 rh_port;	// root hub port the device is reached through
	uint32 route;	// route string, see xhci_child_route()
	area_id trb_area;
	phys_addr_t trb_addr;
	struct xhci_trb *trbs; // [XHCI_MAX_ENDPOINTS - 1][XHCI_ENDPOINT_RING_SIZE]

	area_id input_ctx_area;
	phys_addr_t input_ctx_addr;
	struct xhci_input_device_ctx *input_ctx;

	area_id device_ctx_area;
	phys_addr_t device_ctx_addr;
	struct xhci_device_ctx *device_ctx;

	// A recovery command for this device timed out; finisher thread only.
	bool recovery_timed_out;

	xhci_endpoint endpoints[XHCI_MAX_ENDPOINTS - 1];
};


class XHCI : public BusManager {
public:
	static	status_t			AddTo(Stack *stack);

								XHCI(pci_info *info, pci_device_module_info* pci, pci_device* device, Stack *stack,
									device_node* node, bool trbPrefetchQuirk,
									phys_addr_t dmaHighAddress);
								~XHCI();

	virtual	const char *		TypeName() const { return "xhci"; }

			status_t			Start();
			status_t			Suspend(int32 state);
			status_t			Resume();
	virtual	status_t			SubmitTransfer(Transfer *transfer);
			status_t			SubmitControlRequest(Transfer *transfer);
			status_t			SubmitNormalRequest(Transfer *transfer);
	virtual	status_t			CancelQueuedTransfers(Pipe *pipe, bool force);

	virtual	status_t			StartDebugTransfer(Transfer *transfer);
	virtual	status_t			CheckDebugTransfer(Transfer *transfer);
	virtual	void				CancelDebugTransfer(Transfer *transfer);

	virtual	status_t			NotifyPipeChange(Pipe *pipe,
									usb_change change);

	virtual	Device *			AllocateDevice(Hub *parent,
									int8 hubAddress, uint8 hubPort,
									uint8 parentPort, usb_speed speed);
	virtual	void				FreeDevice(Device *device);

			// Port operations for root hub
			uint8				PortCount() const { return fPortCount; }
			status_t			GetPortStatus(uint8 index,
									usb_port_status *status);
			status_t			SetPortFeature(uint8 index, uint16 feature);
			status_t			ClearPortFeature(uint8 index, uint16 feature);

			status_t			GetPortSpeed(uint8 index, usb_speed *speed);

private:
			// Controller resets
			status_t			ControllerReset();
			status_t			ControllerHalt();
			bool				_ControllerGone();
			bool				_IsIntelPortSwitchController() const;
			bool				_IsIntelLynxPointOrSimilar() const;

			// Suspend to RAM
			struct UsbHcSuspendOps _MakeSuspendOps();
	static	status_t			_SuspendCallback(void* cookie, int32 state);
	static	status_t			_ResumeCallback(void* cookie);
	static	bool				_OpsHasController(void* cookie);
	static	bool				_OpsBeginSuspend(void* cookie);
	static	int					_OpsHalt(void* cookie);
	static	void				_OpsDisableInterrupts(void* cookie);
	static	void				_OpsAbortSuspend(void* cookie);
	static	void				_OpsCommitSuspend(void* cookie);
	static	bool				_OpsBeginResume(void* cookie);
	static	int					_OpsResetAndReprogram(void* cookie);
	static	void				_OpsNotifyPorts(void* cookie);
	static	void				_OpsFinishResume(void* cookie);

			// Interrupt functions
	static	int32				InterruptHandler(void *data);
			int32				Interrupt();

			// Device management
			void				CleanupDevice(xhci_device *device);

			// Endpoint management
			status_t			ConfigureEndpoint(xhci_endpoint* ep, uint8 slot,
									uint8 number, uint8 type, bool directionIn,
									uint16 interval, uint16 maxPacketSize,
									usb_speed speed, uint8 maxBurst,
									uint16 bytesPerInterval);
			uint8				_GetEndpointState(xhci_endpoint* ep);
			bool				_MayRecoverHaltedEndpoint(
									xhci_endpoint* endpoint);
			void				_RecoverHaltedEndpoint(xhci_endpoint* ep,
									xhci_td* td);
			status_t			_SetEndpointDequeue(xhci_endpoint* endpoint,
									phys_addr_t dequeue);

			status_t			_InsertEndpointForPipe(Pipe *pipe);
			status_t			_RemoveEndpointForPipe(Pipe *pipe);

			// Event management
	static	int32				EventThread(void *data);
			void				CompleteEvents();
			void				ProcessEvents();
			void				_SetEventDequeue(uint16 index, uint32 flags);

			// Bay Trail quirk: deferred endpoint recovery
	static	int32				RecoveryThread(void *data);
			void				ProcessRecoveryRequests();
			void				QueueEndpointRecovery(xhci_endpoint* endpoint);
			void				PurgeEndpointRecovery(xhci_endpoint* endpoint);
			status_t			RecoverEndpoint(xhci_endpoint* endpoint,
									Transfer** transfers, int32* transfersCount,
									DoublyLinkedList<xhci_td>& freedTDs);
			bool				_IsRecoveryPending(xhci_endpoint* endpoint);
			void				_StartEndpointRecovery(xhci_endpoint* endpoint,
									MutexLocker& locker, phys_addr_t source);
			void				_QuarantineEndpoint(xhci_endpoint* endpoint,
									MutexLocker& locker);
			void				_HandleUnmatchedTransfer(xhci_endpoint* endpoint,
									MutexLocker& locker, uint8 completionCode,
									phys_addr_t source);
			void				_NoteTransferResult(xhci_endpoint* endpoint,
									bool success);

			// Transfer management
	static	int32				FinishThread(void *data);
			void				FinishTransfers();

			// Descriptor management
			status_t			_AllocateChunk(void** logicalAddress,
									phys_addr_t* physicalAddress, size_t size);
			status_t			_FreeChunk(void* logicalAddress,
									phys_addr_t physicalAddress, size_t size);
			xhci_td *			CreateDescriptor(uint32 trbCount,
									uint32 bufferCount, size_t bufferSize);
			void				FreeDescriptor(xhci_td *descriptor);

			size_t				WriteDescriptor(xhci_td *descriptor,
									generic_io_vec *vector, size_t vectorCount, bool physical);
			size_t				ReadDescriptor(xhci_td *descriptor,
									generic_io_vec *vector, size_t vectorCount, bool physical);

			status_t			_LinkDescriptorForPipe(xhci_td *descriptor,
									xhci_endpoint *endpoint);
			status_t			_UnlinkDescriptorForPipe(xhci_td *descriptor,
									xhci_endpoint *endpoint);

			// Command
			void				DumpRing(xhci_trb *trb, uint32 size);
			void				QueueCommand(xhci_trb *trb);
			void				HandleCmdComplete(xhci_trb *trb);
			void				HandleTransferComplete(xhci_trb *trb);
			status_t			DoCommand(xhci_trb *trb);

			// Doorbell
			void				Ring(uint8 slot, uint8 endpoint);

			// Commands
			status_t			Noop();
			status_t			EnableSlot(uint8 *slot);
			status_t			DisableSlot(uint8 slot);
			status_t			SetAddress(uint64 inputContext, bool bsr,
									uint8 slot);
			status_t			ConfigureEndpoint(uint64 inputContext,
									bool deconfigure, uint8 slot);
			status_t			EvaluateContext(uint64 inputContext,
									uint8 slot);
			status_t			ResetEndpoint(bool preserve, xhci_endpoint* endpoint);
			status_t			StopEndpoint(bool suspend, xhci_endpoint* endpoint,
									bool force = false);
			status_t			SetTRDequeue(uint64 dequeue, uint16 stream,
									uint8 endpoint, uint8 slot,
									uint8* completionCode = NULL);
			status_t			ResetDevice(uint8 slot);

			// Operational register functions
	inline	void				WriteOpReg(uint32 reg, uint32 value);
	inline	uint32				ReadOpReg(uint32 reg);
	inline	status_t			WaitOpBits(uint32 reg, uint32 mask, uint32 expected,
									bigtime_t timeout = 250000);

			// Capability register functions
	inline	uint32				ReadCapReg32(uint32 reg);
	inline	void				WriteCapReg32(uint32 reg, uint32 value);

			// Runtime register functions
	inline	uint32				ReadRunReg32(uint32 reg);
	inline	void				WriteRunReg32(uint32 reg, uint32 value);

			// Doorbell register functions
	inline	uint32				ReadDoorReg32(uint32 reg);
	inline	void				WriteDoorReg32(uint32 reg, uint32 value);

			// Context functions
	inline	addr_t				_OffsetContextAddr(addr_t p);
	inline	uint32				_ReadContext(uint32* p);
	inline	void				_WriteContext(uint32* p, uint32 value);
	inline	uint64				_ReadContext(uint64* p);
	inline	void				_WriteContext(uint64* p, uint64 value);

			void				_SwitchIntelPorts();

private:
			area_id				fRegisterArea;
			uint8 *				fRegisters;
			uint32				fCapabilityRegisterOffset;
			uint32				fOperationalRegisterOffset;
			uint32				fRuntimeRegisterOffset;
			uint32				fDoorbellRegisterOffset;

			pci_info *			fPCIInfo;
			pci_device_module_info* fPci;
			pci_device*			fDevice;

			Stack *				fStack;
			uint32				fIRQ;
			bool				fUseMSI;
			bool				fBayTrail;
			uint32				fTrbPad;
			uint32				fRingStride;

			// Exclusive end of the controller's DMA window, 0 if it is not
			// restricted beyond 4 GiB; fAllocator is then NULL and the stack's
			// chunk allocator is used.
			phys_addr_t			fDmaHighAddress;
			PhysicalMemoryAllocator* fAllocator;

			area_id				fErstArea;
			phys_addr_t			fErstPhys;
			phys_addr_t			fCmdRingPhys;
			xhci_erst_element *	fErst;
			xhci_trb *			fEventRing;
			xhci_trb *			fCmdRing;
			uint64				fCmdAddr;
			uint32				fCmdResult[2];

			area_id				fDcbaArea;
			phys_addr_t			fDcbaPhys;
			struct xhci_device_context_array * fDcba;

			spinlock			fSpinlock;

			sem_id				fCmdCompSem;
			bool				fStopThreads;
			int32				fGone;
				// the controller has disappeared from the bus

			mutex				fSuspendLock;
			bool				fSuspending;
			int32				fSuspended;
			bool				fSleepRegistered;
			uint32				fSavedCmd;

			// Root Hub
			XHCIRootHub *		fRootHub;

			// Port management
			uint8				fPortCount;
			uint8				fSlotCount;
			usb_speed			fPortSpeeds[XHCI_MAX_PORTS];
			bool				fPortGoneChange[XHCI_MAX_PORTS];
				// a disconnect still to be reported after the controller left

			// Scratchpad
			uint32				fScratchpadCount;
			area_id				fScratchpadArea[XHCI_MAX_SCRATCHPADS];
			void *				fScratchpad[XHCI_MAX_SCRATCHPADS];

			// Devices
			struct xhci_device	fDevices[XHCI_MAX_DEVICES];
			int32				fContextSizeShift; // 0/1 for 32/64 bytes

			// Transfers
			mutex				fFinishedLock;
			DoublyLinkedList<xhci_td> fFinishedList;
			sem_id				fFinishTransfersSem;
			thread_id			fFinishThread;

			// Events
			sem_id				fEventSem;
			thread_id			fEventThread;
			mutex				fEventLock;
			uint16				fEventIdx;
			uint16				fCmdIdx;
			uint8				fEventCcs;
			uint8				fCmdCcs;

			// Deferred endpoint recovery (Bay Trail only). Recovery commands use
			// DoCommand(), which waits for a command-completion event, so they must
			// never be issued from ProcessEvents() (the event thread would wait on
			// an event only it can dispatch).
			sem_id				fRecoverySem;
			thread_id			fRecoveryThread;
			mutex				fRecoveryLock;
			// Held by RecoverEndpoint() and _RecoverHaltedEndpoint(), so that
			// PurgeEndpointRecovery() can wait for them. Taken before the
			// endpoint's resyncLock. CancelQueuedTransfers() only takes that
			// one: the commands to a device that is gone take long to time out,
			// and the other devices should not wait for that.
			mutex				fRecoveryCommandLock;
			xhci_endpoint*		fRecoveryQueue[XHCI_MAX_RECOVERY_REQUESTS];
			uint32				fRecoveryHead;
			uint32				fRecoveryCount;
			xhci_endpoint*		fRecoveryRunning;

			// Transfer error log rate limiting; guarded by fEventLock.
			bigtime_t			fLastTransferErrorLog;
			uint32				fSuppressedTransferErrors;
			uint8				fLastTransferErrorCode;

			uint32				fExitLatMax;
};


class XHCIRootHub : public Hub {
public:
									XHCIRootHub(Object *rootObject,
										int8 deviceAddress);

static	status_t					ProcessTransfer(XHCI *ehci,
										Transfer *transfer);
};


#endif // !XHCI_H
