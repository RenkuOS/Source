/*
 * Copyright 2011, Gabriel Hartmann, gabriel.hartmann@gmail.com.
 * Copyright 2011, Jérôme Duval, korli@users.berlios.de.
 * Copyright 2009, Ithamar Adema, <ithamar.adema@team-embedded.nl>.
 * Distributed under the terms of the MIT License.
 */
#ifndef _UVC_CAM_DEVICE_H
#define _UVC_CAM_DEVICE_H


#include "CamDevice.h"
#include "USB_video.h"

#include <DataIO.h>
#include <TranslationDefs.h>
#include <usb/USB_video.h>


class UVCCamDevice : public CamDevice {
public:
								UVCCamDevice(CamDeviceAddon &_addon,
									BUSBDevice* _device);
	virtual						~UVCCamDevice();

	virtual bool				SupportsIsochronous();
	virtual status_t			StartTransfer();
	virtual status_t			StopTransfer();
	virtual status_t			SuggestVideoFrame(uint32 &width,
									uint32 &height);
	virtual status_t			AcceptVideoFrame(uint32 &width,
									uint32 &height);
	virtual status_t			PreferredVideoFrame(uint32 &width,
									uint32 &height);
	virtual void				SetFrameRate(float framesPerSecond);
	virtual float				FrameRate() const;
	virtual void				AddParameters(BParameterGroup *group,
									int32 &index);
	virtual status_t			GetParameterValue(int32 id,
									bigtime_t *last_change, void *value,
									size_t *size);
	virtual status_t			SetParameterValue(int32 id, bigtime_t when,
									const void *value, size_t size);
	virtual status_t			FillFrameBuffer(BBuffer *buffer,
									bigtime_t *stamp = NULL);

private:
			void				_ParseVideoControl(
									const usbvc_class_descriptor* descriptor,
									size_t len);
			void				_ParseVideoStreaming(
									const usbvc_class_descriptor* descriptor,
									size_t len);
			status_t			_ProbeCommitFormat();
			uint32				_WantedFrameInterval() const;
			uint32				_SelectFrameInterval(
									const usb_video_frame_descriptor*
										descriptor);
			status_t			_SelectBestAlternate();
			status_t			_SelectIdleAlternate();
			bool				_CanDecodeMJPEG();
			void				_AddResolutionParameter(
									BParameterGroup* group);
			void				_DecodeColor(uint8* dst, const uint8* src,
									size_t srcLength, int32 width,
									int32 height);
			bool				_FindJPEGTranslator();
			status_t			_DecodeMJPEG(uint8* dst, const uint8* src,
									size_t srcLength, int32 width,
									int32 height);

			void				_AddProcessingParameter(BParameterGroup* group,
									int32 index,
									const usb_video_processing_unit_descriptor*
										descriptor);
			float				_AddParameter(BParameterGroup* group,
									BParameterGroup** subgroup, int32 index,
									uint16 wValue, const char* name);
			uint8 				_AddAutoParameter(BParameterGroup* subgroup,
									int32 index, uint16 wValue);
			status_t			_SetParameterValue(uint16 wValue,
									int16 setValue);
			status_t			_SetParameterValue(uint16 wValue,
									int8 setValue);


			usbvc_interface_header_descriptor *fHeaderDescriptor;

			const BUSBEndpoint*	fInterruptIn;
			const BUSBConfiguration* fVideoConfiguration;
				// the configuration with the video interfaces
			uint32				fControlIndex;
			uint16				fControlRequestIndex;
			uint32				fStreamingIndex;
			uint32				fUncompressedFormatIndex;
			uint32				fMJPEGFormatIndex;
			uint32				fFormatIndex;
			uint32				fFrameIndex;
			uint32				fFrameInterval;
			float				fRequestedFrameRate;
			uint32				fPreferredWidth;
			uint32				fPreferredHeight;
				// the size chosen through the resolution parameter, used
				// when the consumer leaves the size to the camera
			bigtime_t			fResolutionChange;
			bool				fCompressed;
			bool				fJPEGTranslatorChecked;
			bool				fHasJPEGTranslator;
			translator_id		fJPEGTranslator;
			BMallocIO			fDecodeBuffer;
			uint32				fMaxVideoFrameSize;
			uint32				fMaxPayloadTransferSize;

			BList				fUncompressedFrames;
			BList				fMJPEGFrames;

			float				fBrightness;
			float				fContrast;
			float				fHue;
			float				fSaturation;
			float				fSharpness;
			float				fGamma;
			float				fWBTemp;
			float				fWBComponent;
			float				fBacklightCompensation;
			float				fGain;

			bool				fBinaryBacklightCompensation;

			int					fWBTempAuto;
			int					fWBCompAuto;
			int					fHueAuto;
			int					fBacklightCompensationBinary;
			int					fPowerlineFrequency;


};


class UVCCamDeviceAddon : public CamDeviceAddon {
public:
								UVCCamDeviceAddon(WebCamMediaAddOn* webcam);
	virtual 					~UVCCamDeviceAddon();

	virtual const char*			BrandName();
	virtual UVCCamDevice*		Instantiate(CamRoster &roster,
									BUSBDevice *from);
};

#endif /* _UVC_CAM_DEVICE_H */

