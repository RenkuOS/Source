/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */
#ifndef RESIZE_PARAMS_PANEL_H
#define RESIZE_PARAMS_PANEL_H


#include "AbstractParametersPanel.h"


class BSlider;
class BStringView;


class ResizeParametersPanel : public AbstractParametersPanel {
public:
								ResizeParametersPanel(BWindow* window,
									BPartition* partition, off_t minSize,
									off_t maxSize);
	virtual						~ResizeParametersPanel();

			status_t			Go(off_t& size);

	virtual	void				MessageReceived(BMessage* message);

protected:
	virtual bool				NeedsEditor() const;
	virtual status_t			ParametersReceived(const BString& parameters,
									BMessage& storage);
	virtual	void				AddControls(BLayoutBuilder::Group<>& builder,
									BView* editorView);

private:
			void				_CreateControls();

			off_t				_SliderSize() const;
			void				_SetSliderSize(off_t size);
			void				_UpdateSizeTextControl();
			void				_Validate();

private:
			BPartition*			fPartition;
			off_t				fCurrentSize;
			off_t				fMinSize;
			off_t				fMaxSize;
			off_t				fRequestedSize;
			off_t				fValidatedSize;
			off_t				fGranularity;

			BStringView*		fCurrentSizeView;
			BStringView*		fMinSizeView;
			BStringView*		fMaxSizeView;
			BSlider*			fSizeSlider;
			BTextControl*		fSizeTextControl;
			BStringView*		fResultView;
};


#endif // RESIZE_PARAMS_PANEL_H
