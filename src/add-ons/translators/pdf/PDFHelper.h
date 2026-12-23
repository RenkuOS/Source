/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */
#ifndef PDF_HELPER_H
#define PDF_HELPER_H


#include <SupportDefs.h>


// The PDF work runs in a process of its own, because every PDF renderer can
// be made to use all memory or to run for hours by a file of a few kB, and
// PDFium ends the process when memory runs out. The translator starts its own
// executable with these arguments; the input is file descriptor 0 and the
// output file descriptor 1:
//
//	--pdf-read <page, from 1> <dpi> all|header|data
//		PDF to the number of pages (int32), then a Be bitmap
//	--pdf-write <dpi>
//		Be bitmap to PDF

#define PDF_HELPER_READ		"--pdf-read"
#define PDF_HELPER_WRITE	"--pdf-write"
#define PDF_READ_ALL		"all"
#define PDF_READ_HEADER		"header"
#define PDF_READ_DATA		"data"


bool	is_pdf_helper(int argc, char** argv);
int		pdf_helper_main(int argc, char** argv);


#endif	// PDF_HELPER_H
