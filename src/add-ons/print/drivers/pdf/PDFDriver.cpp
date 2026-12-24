/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 *
 * SPDX-License-Identifier: MIT
 */

/*!	The "Save as PDF" printer. What an application prints becomes a PDF file
	with real text. The entry points and the settings windows are those of the
	Preview driver.
*/


#include <unicode/ulocdata.h>
	// before the locale headers, which declare the namespace of ICU otherwise

#include <Alert.h>
#include <File.h>
#include <FormattingConventions.h>
#include <Locale.h>
#include <Picture.h>

#include <fpdf_save.h>
#include <fpdfview.h>

#include "MarginView.h"
#include "PDFCanvas.h"
#include "PrinterData.h"
#include "PrinterDriver.h"
#include "PrintJobReader.h"
#include "Transport.h"


class PDFDriver : public PrinterDriver {
public:
								PDFDriver(BNode* printer);

	virtual	status_t			PrintJob(BFile* jobFile, BMessage* jobMessage);
	virtual	BMessage*			GetDefaultSettings();

private:
			status_t			_WriteDocument(PrintJobReader& reader,
									Transport& transport);
			status_t			_DrawPages(PrintJobReader& reader,
									FPDF_DOCUMENT document, PDFFonts& fonts);
};


struct TransportWriter : FPDF_FILEWRITE {
	Transport*	transport;
};


static int
write_block(FPDF_FILEWRITE* writer, const void* data, unsigned long size)
{
	// PDFium does not know exceptions
	try {
		static_cast<TransportWriter*>(writer)->transport->Write(data, size);
		return 1;
	} catch (TransportException&) {
		return 0;
	}
}


PDFDriver::PDFDriver(BNode* printer)
	:
	PrinterDriver(printer)
{
}


status_t
PDFDriver::PrintJob(BFile* jobFile, BMessage* jobMessage)
{
	PrintJobReader reader(jobFile);
	if (reader.InitCheck() != B_OK)
		return B_BAD_DATA;

	PrinterData printer(PrinterNode());
	printer.Load();
	Transport transport(&printer);
	if (transport.IsPrintToFileCanceled())
		return B_OK;
	if (transport.IsCanceled()) {
		// the transport has told the user why, and the job can be restarted
		return B_ERROR;
	}

	status_t status = B_ERROR;
	if (!transport.CheckAbort()) {
		FPDF_InitLibrary();
		status = _WriteDocument(reader, transport);
		FPDF_DestroyLibrary();
	}
	if (status != B_OK) {
		BAlert* alert = new BAlert("Save as PDF",
			"The PDF file could not be written.", "OK", NULL, NULL,
			B_WIDTH_AS_USUAL, B_STOP_ALERT);
		alert->SetFlags(alert->Flags() | B_CLOSE_ON_ESCAPE);
		alert->Go();
	}
	return status;
}


/*!	The paper is Letter or A4, what ICU has for the region of the user. The
	margins are those that PageSetupWindow starts with, and the fields with
	"preview:" and the units are what it shows.
*/
BMessage*
PDFDriver::GetDefaultSettings()
{
	// not the measurement system: Canada, for one, is metric and uses Letter
	BFormattingConventions conventions;
	BLocale::Default()->GetFormattingConventions(&conventions);
	int32_t height = 0;
	int32_t width = 0;
	UErrorCode error = U_ZERO_ERROR;
	ulocdata_getPaperSize(conventions.ID(), &height, &width, &error);
	const bool useA4 = U_FAILURE(error) || height != 279;
		// in millimeters
	const BRect paper(0, 0, useA4 ? 595 : 612, useA4 ? 842 : 792);
	const BRect printable = paper.InsetByCopy(28.34, 28.34);

	BMessage* settings = PrinterDriver::GetDefaultSettings();
	settings->SetRect("paper_rect", paper);
	settings->SetRect("printable_rect", printable);
	settings->SetRect("preview:paper_rect", paper);
	settings->SetRect("preview:printable_rect", printable);
	settings->SetString("preview:paper_size", useA4 ? "A4" : "Letter");
	settings->SetInt32("units", useA4 ? kUnitCM : kUnitInch);
	return settings;
}


status_t
PDFDriver::_WriteDocument(PrintJobReader& reader, Transport& transport)
{
	FPDF_DOCUMENT document = FPDF_CreateNewDocument();
	if (document == NULL)
		return B_NO_MEMORY;

	status_t status;
	{
		PDFFonts fonts(document);
		status = _DrawPages(reader, document, fonts);
		if (status == B_OK) {
			TransportWriter writer = {};
			writer.version = 1;
			writer.WriteBlock = &write_block;
			writer.transport = &transport;
			if (!FPDF_SaveAsCopy(document, &writer, FPDF_SUBSET_NEW_FONTS))
				status = B_IO_ERROR;
		}
	}
	FPDF_CloseDocument(document);
	return status;
}


status_t
PDFDriver::_DrawPages(PrintJobReader& reader, FPDF_DOCUMENT document,
	PDFFonts& fonts)
{
	// The rectangles are in the units of the application: at a scale of 50 %
	// they are twice as large as the paper.
	float scale;
	if (reader.JobSettings()->FindFloat("scale", &scale) != B_OK
		|| !(scale > 0)) {
		scale = 100;
	}
	scale /= 100;
	const BRect paper = reader.PaperRect();
	if (!paper.IsValid())
		return B_BAD_DATA;
	const BPoint offset = reader.PrintableRect().LeftTop();

	for (int32 i = 0; i < reader.NumberOfPages(); i++) {
		PrintJobPage jobPage;
		status_t status = reader.GetPage(i, jobPage);
		if (status != B_OK)
			return status;

		FPDF_PAGE page = FPDFPage_New(document, i, paper.Width() * scale,
			paper.Height() * scale);
		if (page == NULL)
			return B_NO_MEMORY;
		PDFCanvas canvas(document, page, scale, fonts);
		for (int32 j = 0; status == B_OK && j < jobPage.NumberOfPictures();
				j++) {
			BPicture picture;
			BPoint where;
			BRect rect;
			status = jobPage.NextPicture(picture, where, rect);
			if (status == B_OK)
				status = canvas.Draw(picture, offset + where);
		}
		if (status == B_OK && !FPDFPage_GenerateContent(page))
			status = B_ERROR;
		FPDF_ClosePage(page);
		if (status != B_OK)
			return status;
	}
	return B_OK;
}


PrinterDriver*
instanciate_driver(BNode* printer)
{
	return new PDFDriver(printer);
}
