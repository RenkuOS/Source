/*
 * Copyright 2008-2011, Clemens Zeidler <haiku@clemens-zeidler.de>
 * Copyright 2022-2025, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */
#ifndef MOVEMENT_MAKER_H
#define MOVEMENT_MAKER_H

#include <OS.h>

#include <keyboard_mouse_driver.h>
#include <touchpad_settings.h>


class MovementMaker {
public:
								MovementMaker();

			void				SetSpecs(const touchpad_specs& specs);
			void				SetSettings(const touchpad_settings& settings);

			float				xDelta;
			float				yDelta;

			float				scrolling_x;
			float				scrolling_y;
	
protected:
			void				StartNewMovment();
			void				GetMovement(uint32 posX, uint32 posY);
			void				GetScrolling(uint32 posX, uint32 posY, bool reverse);

			touchpad_specs		fSpecs;
			touchpad_settings	fSettings;

			int8				fSpeed;
			int16				fAreaWidth;
			int16				fAreaHeight;

			float				fLastScrollRawX;
			float				fLastScrollRawY;

private:
			void				_GetRawMovement(uint32 posX, uint32 posY);
			void				_GetScaledMovement(uint32 posX, uint32 posY);
			void				_ComputeAcceleration(int8 accel_factor);

			
			bool				fMovementMakerStarted;

protected:
			uint32				fPreviousX;
			uint32				fPreviousY;

private:
			float				fDeltaSumX;
			float				fDeltaSumY;
			uint8				fIdlePacketsX;
			uint8				fIdlePacketsY;

			// Synaptics units per unit of the pad, 0 if its size is unknown
			float				fUnitScale;
			float				fPositionX;
			float				fPositionY;

			int8				fSmallMovement;
};


enum button_ids
{
	kNoButton = 0x00,
	kLeftButton = 0x01,
	kRightButton = 0x02,
	kMiddleButton = 0x04
};


class TouchpadMovement : public MovementMaker {
public:
								TouchpadMovement();
	virtual						~TouchpadMovement();

			status_t			EventToMovement(const touchpad_movement *event,
									mouse_movement *movement, bigtime_t &repeatTimeout);

			bool				ConsumeWorkspaceSwipe(int32& deltaX,
									int32& deltaY);

			bigtime_t			click_speed;
private:
			void				_UpdateButtons(mouse_movement *movement);
			bool				_EdgeMotion(const touchpad_movement *event,
									mouse_movement *movement, bool validStart);
	inline	bool				_ClickFingerButtonEmulator(touchpad_movement *event);
	inline	void				_SoftwareButtonAreas(touchpad_movement *event);
	inline	void				_NoTouchToMovement(const touchpad_movement *event,
									mouse_movement *movement);
	inline	void				_MoveToMovement(const touchpad_movement *event,
									mouse_movement *movement);
	inline	bool				_CheckScrollingToMovement(const touchpad_movement *event,
									mouse_movement *movement);
	inline	void				_CheckTapStarted(const touchpad_movement *event);
	inline	void				_StopInertia();
	inline	void				_StepInertia(mouse_movement *movement);
	inline	bool				_HandleMultiFingerGestures(
									const touchpad_movement *event,
									mouse_movement *movement);


			bool				fMovementStarted;
			bool				fScrollingStarted;
			bool				fTapStarted;
			bigtime_t			fTapTime;
			bigtime_t			fTapMaxDuration;
			int32				fTapDeltaX;
			int32				fTapDeltaY;
			int32				fTapClicks;
			int32				fTapFingers;
			bool				fTapdragStarted;
			bool				fPendingTapRelease;

			bool				fValidEdgeMotion;
			bigtime_t			fLastEdgeMotion;
			float				fRestEdgeMotion;

			bool				fDoubleClick;

			bigtime_t			fClickLastTime;
			int32				fClickCount;
			uint32				fButtonsState;

			// Latched physical clickpad button & press/release anti-jitter
			uint8				fLatchedClickButton;
			uint8				fLastRawButtons;
			uint8				fPrevPhysicalButtons;
			bigtime_t			fClickStabilizeUntil;
			int32				fClickStabilizeAccumX;
			int32				fClickStabilizeAccumY;

			// Soft axis-lock and inertial (momentum) two-finger scrolling
			bool				fWasTwoFingerScrolling;
			bool				fTwoFingerScrollBrokenOut;
			uint32				fScrollStartX;
			uint32				fScrollStartY;
			bool				fWasMultiFinger;
			bool				fInertiaActive;
			float				fScrollLockX;
			float				fScrollLockY;
			float				fScrollVelX;
			float				fScrollVelY;
			float				fInertiaAccumX;
			float				fInertiaAccumY;
			bigtime_t			fLastScrollTime;
			bigtime_t			fLastInertiaTime;

			// Three-finger drag and four-finger workspace swipe gestures
			bool				fThreeFingerActive;
			bool				fThreeFingerDragging;
			float				fThreeFingerAccumX;
			float				fThreeFingerAccumY;

			bool				fFourFingerActive;
			bool				fFourFingerTriggered;
			int32				fFourFingerStartX;
			int32				fFourFingerStartY;
			int32				fPendingSwipeX;
			int32				fPendingSwipeY;
};


#endif
