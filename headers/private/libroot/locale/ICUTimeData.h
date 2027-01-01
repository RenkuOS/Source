/*
 * Copyright 2010-2011, Oliver Tappe, zooey@hirschkaefer.de.
 * Distributed under the terms of the MIT License.
 */
#ifndef _ICU_TIME_DATA_H
#define _ICU_TIME_DATA_H


#include "ICUCategoryData.h"
#include "LocaleBackend.h"

#include <pthread.h>

#include <unicode/datefmt.h>

#include <timelocal.h>


namespace BPrivate {
namespace Libroot {


class ICUMessagesData;


class ICUTimeData : public ICUCategoryData {
	typedef	ICUCategoryData		inherited;
public:
								ICUTimeData(pthread_key_t tlsKey,
									struct lc_time_t& lcTimeInfo,
									const ICUMessagesData& messagesData);
								~ICUTimeData();

			void				Initialize(LocaleTimeDataBridge* dataBridge);

	virtual	status_t			SetTo(const U_NAMESPACE_QUALIFIER Locale&
										locale,
									const char* posixLocaleName);
	virtual	status_t			SetToPosix();

			void				LoadStrings();

			const char*			GetLanginfo(int index);

			const U_NAMESPACE_QUALIFIER Locale&	ICULocaleForStrings() const;

private:
			status_t			_LoadStrings();
			void				_SetPosixStrings();

			status_t			_SetLCTimeEntries(const U_NAMESPACE_QUALIFIER
										UnicodeString* strings,
									char* destination, int entrySize,
									int count, int maxCount);
			status_t			_SetLCTimePattern(U_NAMESPACE_QUALIFIER
										DateFormat* format,
									char* destination, int destinationSize);

			char				fMon[12][64];
			char				fMonth[12][128];
			char				fWday[7][64];
			char				fWeekday[7][128];
			char				fTimeFormat[64];
			char				fDateFormat[64];
			char				fDateTimeFormat[128];
			char				fAm[64];
			char				fPm[64];
			char				fDateTimeZoneFormat[32];
			char				fAltMonth[12][128];
			char				fMonthDayOrder[4];
			char				fAmPmFormat[32];

			struct lc_time_t&	fLCTimeInfo;

			LocaleTimeDataBridge*	fDataBridge;

			const ICUMessagesData&	fMessagesData;

			U_NAMESPACE_QUALIFIER Locale	fStringsLocale;
			pthread_mutex_t		fStringsLock;
			int32				fStringsLoaded;
};


}	// namespace Libroot
}	// namespace BPrivate


#endif	// _ICU_TIME_DATA_H
