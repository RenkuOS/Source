/*
 * Copyright 2007 Haiku Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef _MIXER_SETTINGS_H
#define _MIXER_SETTINGS_H


#include <Message.h>
#include <Path.h>

class BLocker;
class MixerInput;
class MixerOutput;


#define MAX_INPUT_SETTINGS	50

// What a one-channel output plays: the stereo pair's left
// channel, its right channel, or their average.
enum {
	MONO_OUTPUT_SUM = 0,
	MONO_OUTPUT_LEFT = 1,
	MONO_OUTPUT_RIGHT = 2
};

class MixerSettings {
	public:
										MixerSettings();
										~MixerSettings();
	
		void							SetSettingsFile(const char *file);

		bool							AttenuateOutput();
		void							SetAttenuateOutput(bool yesno);

		bool							UseBalanceControl();
		void							SetUseBalanceControl(bool yesno);

		bool							AllowOutputChannelRemapping();
		void							SetAllowOutputChannelRemapping(bool yesno);

		bool							AllowInputChannelRemapping();
		void							SetAllowInputChannelRemapping(bool yesno);

		int								InputGainControls();
		void							SetInputGainControls(int value);

		int								ResamplingAlgorithm();
		void							SetResamplingAlgorithm(int value);

		bool							RefuseOutputFormatChange();
		void							SetRefuseOutputFormatChange(bool yesno);

		bool							RefuseInputFormatChange();
		void							SetRefuseInputFormatChange(bool yesno);

		int								MonoOutputSource();
		void							SetMonoOutputSource(int value);

		void							SaveConnectionSettings(MixerInput *input);
		void							LoadConnectionSettings(MixerInput *input);

		void							SaveConnectionSettings(MixerOutput *output);
		void							LoadConnectionSettings(MixerOutput *output);
	
	protected:
		void							StartDeferredSave();
		void							StopDeferredSave();
	
		void							Save();
		void							Load();

		static int32 					_save_thread_(void *arg);
		void 							SaveThread();

		BLocker							*fLocker;
		BPath							*fSettingsFile;
		volatile bool					fSettingsDirty;
		volatile bigtime_t				fSettingsLastChange;
		volatile thread_id				fSaveThread;
		volatile sem_id					fSaveThreadWaitSem;
		volatile bool					fSaveThreadRunning;

		struct settings {
			bool	AttenuateOutput;
			bool	UseBalanceControl;
			bool	AllowOutputChannelRemapping;
			bool	AllowInputChannelRemapping;
			int		InputGainControls;
			int		ResamplingAlgorithm;
			bool	RefuseOutputFormatChange;
			bool	RefuseInputFormatChange;
		};
	
		volatile settings				fSettings;
		// Saved on its own, as the settings struct's size is checked.
		volatile int					fMonoOutputSource;

		BMessage						fOutputSetting;
		BMessage						fInputSetting[MAX_INPUT_SETTINGS];
};

#endif	// _MIXER_SETTINGS_H
