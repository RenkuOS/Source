/*
 * Copyright 2011-2015, Haiku, Inc. All Rights Reserved.
 * Distributed under the terms of the MIT License.
 *
 * Authors:
 *		Michael Lotz, mmlr@mlotz.ch
 *		Alexander von Gluck IV, kallisti5@unixzen.com
 */
#ifndef INTEL_PORTS_H
#define INTEL_PORTS_H


#include <dp.h>
#include <edid.h>

#include "intel_extreme.h"

#include "HaswellHDMI.h"
#include "Pipes.h"
#include "pll.h"


#define MAX_PORTS	20	// a generous upper bound

struct pll_limits;
struct i2c_bus;

enum port_type {
	INTEL_PORT_TYPE_ANY,		// wildcard for lookup functions
	INTEL_PORT_TYPE_ANALOG,
	INTEL_PORT_TYPE_DVI,
	INTEL_PORT_TYPE_LVDS,
	INTEL_PORT_TYPE_DP,
	INTEL_PORT_TYPE_eDP,
	INTEL_PORT_TYPE_HDMI
};


class Port {
public:
									Port(port_index index,
										const char* baseName);
virtual								~Port();

virtual	uint32						Type() const = 0;
		const char*					PortName() const
										{ return fPortName; }

		port_index					PortIndex() const
										{ return fPortIndex; }

virtual	bool						IsConnected() = 0;
								// a panel built into the machine
virtual	bool						IsInternalPanel() { return false; }

virtual	status_t					SetPipe(Pipe* pipe);
		::Pipe*						GetPipe()
										{ return fPipe; };

virtual	status_t					Power(bool enabled);

		bool						HasEDID();
virtual	status_t					GetEDID(edid1_info* edid,
										bool forceRead = false);
virtual	status_t					SetupI2c(struct i2c_bus *bus);
virtual status_t					SetupI2cFallback(struct i2c_bus *bus);

virtual	status_t					GetPLLLimits(pll_limits& limits);

virtual status_t					SetDisplayMode(display_mode* mode,
										uint32 colorMode) { return B_ERROR; };

								// the timing the port sends for the mode; true
								// when a panel scales it from its own timing;
								// quiet: no trace (called for each listed mode)
virtual	bool						ScaledTiming(const display_mode& mode,
										display_timing& hardware, bool quiet);

virtual pipe_index					PipePreference();

								// highest pixel clock (kHz) the sink path allows, 0 = no limit
virtual	uint32						MaxPixelClock() { return 0; }
								// whether a PLL setting exists for the pixel clock (kHz)
virtual	bool						SupportsPixelClock(uint32 pixelClock) { return true; }
virtual	bool						KeepWhenDisconnected() { return false; }
virtual	bool						RefreshConnection(bool allowTeardown = true)
										{ return false; }

protected:
		void						_SetName(const char* name);

static	status_t					_GetI2CSignals(void* cookie, int* _clock,
										int* _data);
static	status_t					_SetI2CSignals(void* cookie, int clock,
										int data);
		bool						_IsPortInVBT(uint32* foundIndex = NULL);
		bool						_IsDisplayPortInVBT();
		bool						_IsHdmiInVBT();
		bool						_IsEDPPort();
		addr_t						_DDCPin();
		status_t					_SetupDpAuxI2c(struct i2c_bus *bus);

		ssize_t						_DpAuxTransfer(dp_aux_msg* message);
		ssize_t						_DpAuxTransfer(uint8* transmitBuffer, uint8 transmitSize,
										uint8* receiveBuffer, uint8 receiveSize);
		status_t					_DpAuxSendReceive(uint32 slave_address,
										const uint8 *writeBuffer, size_t writeLength,
										uint8 *readBuffer, size_t readLength);
static 	status_t					_DpAuxSendReceiveHook(const struct i2c_bus *bus,
										uint32 slave_address, const uint8 *writeBuffer,
										size_t writeLength, uint8 *readBuffer,
										size_t readLength);
		aux_channel					_DpAuxChannel();

		display_mode				fCurrentMode;
		Pipe*						fPipe;

		status_t					fEDIDState;
		edid1_info					fEDIDInfo;

private:
virtual	addr_t						_DDCRegister() = 0;
virtual addr_t						_PortRegister() = 0;

		port_index					fPortIndex;
		char*						fPortName;
};


class AnalogPort : public Port {
public:
									AnalogPort();

virtual	uint32						Type() const
										{ return INTEL_PORT_TYPE_ANALOG; }

virtual	bool						IsConnected();

virtual status_t					SetDisplayMode(display_mode* mode,
										uint32 colorMode);

protected:
virtual	addr_t						_DDCRegister();
virtual addr_t						_PortRegister();
};


class LVDSPort : public Port {
public:
									LVDSPort();

virtual	uint32						Type() const
										{ return INTEL_PORT_TYPE_LVDS; }

virtual	bool						IsConnected();
virtual	bool						IsInternalPanel() { return true; }

virtual status_t					SetDisplayMode(display_mode* mode,
										uint32 colorMode);
virtual	bool						ScaledTiming(const display_mode& mode,
										display_timing& hardware, bool quiet);

virtual pipe_index					PipePreference();

protected:
virtual	addr_t						_DDCRegister();
virtual addr_t						_PortRegister();
};


class DigitalPort : public Port {
public:
									DigitalPort(
										port_index index = INTEL_PORT_B,
										const char* baseName = "DVI");

virtual	uint32						Type() const
										{ return INTEL_PORT_TYPE_DVI; }

virtual	bool						IsConnected();

virtual status_t					SetDisplayMode(display_mode* mode,
										uint32 colorMode);

protected:
virtual	addr_t						_DDCRegister();
virtual addr_t						_PortRegister();
};


class HDMIPort : public DigitalPort {
public:
									HDMIPort(port_index index);

virtual	uint32						Type() const
										{ return INTEL_PORT_TYPE_HDMI; }

virtual	bool						IsConnected();
virtual	status_t					Power(bool enabled);
virtual	pipe_index					PipePreference();

virtual	uint32						MaxPixelClock();

protected:
virtual addr_t						_PortRegister();
};


class DisplayPort : public Port {
public:
									DisplayPort(port_index index,
										const char* baseName = "DisplayPort");

virtual	uint32						Type() const
										{ return INTEL_PORT_TYPE_DP; }

virtual	status_t					SetPipe(Pipe* pipe);
virtual	status_t					SetupI2c(i2c_bus *bus);

virtual	bool						IsConnected();
virtual	bool						IsInternalPanel();

virtual status_t					SetDisplayMode(display_mode* mode,
										uint32 colorMode);
virtual	bool						ScaledTiming(const display_mode& mode,
										display_timing& hardware, bool quiet);

virtual pipe_index					PipePreference();

protected:
virtual	addr_t						_DDCRegister();
virtual	addr_t						_PortRegister();

private:
		status_t					_SetPortLinkGen4(const display_timing& timing);
		status_t					_SetPortLinkGen6(const display_timing& timing);
};


class EmbeddedDisplayPort : public DisplayPort {
public:
									EmbeddedDisplayPort();

virtual	uint32						Type() const
										{ return INTEL_PORT_TYPE_eDP; }

virtual	bool						IsConnected();
virtual	bool						IsInternalPanel() { return true; }
};


class DigitalDisplayInterface : public Port {
public:
									DigitalDisplayInterface(
										port_index index = INTEL_PORT_A,
										const char* baseName = "Digital Display Interface");

virtual	uint32						Type() const
										{ return INTEL_PORT_TYPE_DVI; }

virtual	status_t					Power(bool enabled);

virtual	status_t					SetPipe(Pipe* pipe);
virtual	status_t					SetupI2c(i2c_bus *bus);
virtual status_t					SetupI2cFallback(struct i2c_bus *bus);

virtual	bool						IsConnected();
virtual	bool						IsInternalPanel() { return _IsInternalPanel(); }
virtual	bool						KeepWhenDisconnected();
virtual	bool						RefreshConnection(bool allowTeardown = true);

virtual status_t					SetDisplayMode(display_mode* mode,
										uint32 colorMode);
virtual	bool						ScaledTiming(const display_mode& mode,
										display_timing& hardware, bool quiet);

virtual	uint32						MaxPixelClock();
virtual	bool						SupportsPixelClock(uint32 pixelClock);

protected:
virtual	addr_t						_DDCRegister();
virtual addr_t						_PortRegister();
private:
		uint8						fMaxLanes;

		// Gen12 combo PHY (Alder Lake DDI A..C) sink and link state
		bool						fSinkProbed;
		bool						fDisplayPortSink;
		uint8						fDpcd[16];
		uint8						fDualModeType;
		uint32						fMaxTmdsClock;
		uint32						fLinkRate;
		uint32						fLaneCount;
		uint8						fTrainSet[4];
		bool						fUsedDdcI2c;
		hsw_hotplug_state			fHaswellHotplug;

		status_t					_SetPortLinkGen8(const display_timing& timing,
										uint32 pllSel);
		bool						_IsInternalPanel();

		bool						_IsComboPhyPort();
		bool						_IsHaswellHdmiPort();
		bool						_HasEnabledTranscoder();
static	bool						_HswProbeEdidAndCanLight(void* ctx,
										bool* _edidOk);
static	bool						_HswHasEnabledTranscoder(void* ctx);
		bool						_CanLightPort();
		bool						_IsPortLit(uint32 transcoder);
		void						_ProbeSink();
		void						_DetectDualMode();
		status_t					_DpcdRead(uint32 address, uint8* buffer,
										size_t size);
		status_t					_DpcdWrite(uint32 address, const uint8* buffer,
										size_t size);
		status_t					_ProgramComboPll(int p, int q, int k,
										uint32 dco);
		void						_SetSignalLevels(bool hdmi);
		uint32						_BufferControlBits();
		void						_PowerUpLanes(uint32 laneCount);
		bool						_ReadLiveLink();
		bool						_KeepLitComboDpLink(
										const display_timing& timing,
										uint32 transcoder);
		void						_DisablePort(uint32 transcoder);
		status_t					_EnablePort(const display_timing& timing,
										uint32 transcoder);
		void						_FinishEnablePort(uint32 transcoder);
		bool						_TrainLink(uint32 transcoder);
};


#endif // INTEL_PORTS_H
