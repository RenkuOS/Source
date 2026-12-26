/*
 * Copyright 2026 Akakor. All rights reserved.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Prints two pages as any application does, through the print_server, on a
	printer with the "Save as PDF" driver. The "HP JetDirect" transport brings
	the file back over a local connection, so no file panel is needed. The PDF
	translator then draws the pages, to check the colors at some places.

	usage: save_as_pdf_test [<file to keep the PDF in>]
*/


#include <string>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include <Application.h>
#include <Bitmap.h>
#include <BitmapStream.h>
#include <DataIO.h>
#include <Directory.h>
#include <File.h>
#include <FindDirectory.h>
#include <GradientLinear.h>
#include <Messenger.h>
#include <Path.h>
#include <Picture.h>
#include <PrintJob.h>
#include <Shape.h>
#include <String.h>
#include <TranslationKit.h>
#include <View.h>
#include <Window.h>

#include <pr_server.h>


static const char* const kPrinter = "Save as PDF test";
static const uint16 kPort = 9155;

static const rgb_color kRed = { 220, 30, 30, 255 };
static const rgb_color kGreen = { 20, 160, 60, 255 };
static const rgb_color kBlue = { 30, 60, 200, 255 };
static const rgb_color kWhite = { 255, 255, 255, 255 };

static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("%s %s\n", condition ? "OK" : "FAIL", what);
	if (!condition)
		sFailures++;
}


class TestView : public BView {
public:
	TestView(BRect frame)
		:
		BView(frame, "test", B_FOLLOW_NONE, B_WILL_DRAW),
		fPage(0)
	{
	}

	void SetPage(int32 page)
	{
		fPage = page;
	}

	virtual void Draw(BRect)
	{
		if (fPage == 1)
			_DrawText();
		else if (fPage == 2)
			_DrawShapes();
	}

private:
	void _DrawText()
	{
		SetFont(be_plain_font);
		SetFontSize(12);
		DrawString("Plain: één twee, € 5, ñ ß Ω Ж.", BPoint(20, 30));
		DrawString(" After the pen.");

		SetFont(be_bold_font);
		SetFontSize(18);
		DrawString("Bold heading", BPoint(20, 60));

		SetFont(be_fixed_font);
		SetFontSize(10);
		DrawString("Fixed: int main() { return 0; }", BPoint(20, 80));

		SetFont(be_plain_font);
		SetFontSize(12);
		escapement_delta delta = { 0, 10 };
		DrawString("Justified with wide spaces", BPoint(20, 110), &delta);

		// not in the font: a fallback font has it
		DrawString("Fallback: 日本語 done", BPoint(20, 140));

		BFont font(be_plain_font);
		font.SetSize(14);
		font.SetRotation(30);
		SetFont(&font);
		DrawString("Rotated text", BPoint(20, 260));
		font.SetRotation(0);
		font.SetShear(110);
		SetFont(&font);
		DrawString("Sheared text", BPoint(200, 200));

		SetFont(be_plain_font);
		SetFontSize(12);
		SetHighColor(kBlue);
		DrawString("Blue text", BPoint(200, 230));

		PushState();
		SetScale(2);
		DrawString("Scaled text", BPoint(100, 130));
		PopState();
	}

	void _DrawShapes()
	{
		// what a check looks at is in the comment
		SetHighColor(kRed);
		FillRect(BRect(20, 20, 69, 69));			// (45, 45) red
		StrokeRect(BRect(80, 20, 129, 69));			// (105, 45) white
		SetHighColor(kGreen);
		FillEllipse(BRect(140, 20, 189, 69));		// (165, 45) green
		SetPenSize(5);
		StrokeEllipse(BRect(200, 20, 249, 69));		// (225, 45) white
		StrokeLine(BPoint(260, 45), BPoint(320, 45));	// (290, 45) green
		SetPenSize(1);

		SetHighColor(kBlue);
		FillRoundRect(BRect(20, 90, 69, 139), 15, 15);
													// (45, 115) blue, (21, 91) white
		FillArc(BPoint(105, 115), 25, 25, 0, 90);	// (112, 108) blue,
													// (98, 122) white
		BPoint triangle[] = { BPoint(140, 139), BPoint(165, 90),
			BPoint(190, 139) };
		FillPolygon(triangle, 3);					// (165, 125) blue

		// a shape with an arc: the right half of a circle
		BShape shape;
		shape.MoveTo(BPoint(0, 0));
		shape.ArcTo(25, 25, 0, false, false, BPoint(0, 50));
		shape.Close();
		MovePenTo(225, 90);
		FillShape(&shape);							// (240, 115) blue,
													// (215, 115) white

		SetDrawingMode(B_OP_ALPHA);
		SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
		SetHighColor(255, 0, 0, 128);
		FillRect(BRect(260, 90, 309, 139));			// (285, 115) light red
		SetDrawingMode(B_OP_COPY);

		// a bitmap with four colors, enlarged
		BBitmap bitmap(BRect(0, 0, 1, 1), B_RGB32);
		const rgb_color colors[] = { kRed, kGreen, kBlue, kWhite };
		for (int32 i = 0; i < 4; i++) {
			uint8* pixel = (uint8*)bitmap.Bits()
				+ i / 2 * bitmap.BytesPerRow() + i % 2 * 4;
			pixel[0] = colors[i].blue;
			pixel[1] = colors[i].green;
			pixel[2] = colors[i].red;
			pixel[3] = 255;
		}
		DrawBitmap(&bitmap, BRect(20, 160, 69, 209));
													// (30, 170) red, (60, 170) green,
													// (30, 200) blue

		// scaled and moved by the state, in two levels
		PushState();
		SetOrigin(80, 160);
		SetScale(0.5);
		PushState();
		SetOrigin(20, 20);
		SetHighColor(kGreen);
		FillRect(BRect(0, 0, 39, 39));				// (100, 180) green,
													// (85, 165) white
		PopState();
		PopState();

		PushState();
		BAffineTransform transform;
		transform.RotateBy(BPoint(165, 185), M_PI / 4);
		SetTransform(transform);
		SetHighColor(kRed);
		FillRect(BRect(150, 170, 179, 199));		// (165, 168) red,
													// (151, 171) white
		PopState();

		PushState();
		ClipToRect(BRect(200, 160, 224, 209));
		SetHighColor(kBlue);
		FillRect(BRect(200, 160, 249, 209));		// (212, 185) blue,
													// (240, 185) white
		PopState();

		BGradientLinear gradient(BPoint(260, 160), BPoint(309, 160));
		gradient.AddColor(kGreen, 0);
		gradient.AddColor(kGreen, 255);
		FillRect(BRect(260, 160, 309, 209), gradient);
													// (285, 185) green

		// text on a background, as BTextView draws it
		SetLowColor(kWhite);
		FillRect(BRect(20, 230, 69, 279), B_SOLID_LOW);
		SetHighColor(kBlue);
		SetFont(be_bold_font);
		SetFontSize(60);
		DrawString("I", BPoint(20, 279));			// some blue on this line
	}

	int32	fPage;
};


/*!	Takes one connection, and all that comes from it. */
static status_t
receive_file(void* _file)
{
	BMallocIO* file = (BMallocIO*)_file;
	int server = socket(AF_INET, SOCK_STREAM, 0);
	int on = 1;
	setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
	sockaddr_in address = {};
	address.sin_family = AF_INET;
	address.sin_port = htons(kPort);
	address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	if (server < 0 || bind(server, (sockaddr*)&address, sizeof(address)) != 0
		|| listen(server, 1) != 0) {
		return B_ERROR;
	}
	int client = accept(server, NULL, NULL);
	char buffer[16384];
	ssize_t bytesRead;
	while ((bytesRead = recv(client, buffer, sizeof(buffer), 0)) > 0)
		file->Write(buffer, bytesRead);
	close(client);
	close(server);
	return B_OK;
}


static status_t
write_string(BNode& node, const char* attribute, const char* value)
{
	const ssize_t size = strlen(value) + 1;
	return node.WriteAttr(attribute, B_STRING_TYPE, 0, value, size) == size
		? B_OK : B_ERROR;
}


static status_t
make_printer(BDirectory& printer)
{
	BPath path;
	find_directory(B_USER_PRINTERS_DIRECTORY, &path);
	path.Append(kPrinter);
	create_directory(path.Path(), 0755);
	BString address("127.0.0.1:");
	address << kPort;
	status_t status = printer.SetTo(path.Path());
	if (status != B_OK
		|| write_string(printer, "Printer Name", kPrinter) != B_OK
		|| write_string(printer, "Driver Name", "Save as PDF") != B_OK
		|| write_string(printer, "transport", "HP JetDirect") != B_OK
		|| write_string(printer, "transport_address", address) != B_OK
		|| write_string(printer, "connection", "Local") != B_OK
		|| write_string(printer, "state", "free") != B_OK) {
		return B_ERROR;
	}
	// the type makes the print_server see it
	return printer.WriteAttr("BEOS:TYPE", B_MIME_STRING_TYPE, 0,
		PSRV_PRINTER_FILETYPE, sizeof(PSRV_PRINTER_FILETYPE)) > 0
		? B_OK : B_ERROR;
}


static bool
print_pages(const BMessenger& server, BRect& paper, BRect& printable)
{
	BMessage request(PSRV_GET_DEFAULT_SETTINGS);
	BMessage* settings = new BMessage;
	if (server.SendMessage(&request, settings) != B_OK)
		return false;
	if (settings->FindRect("paper_rect", &paper) != B_OK
		|| settings->FindRect("printable_rect", &printable) != B_OK) {
		return false;
	}
	settings->SetInt32("first_page", 1);
	settings->SetInt32("last_page", 2);

	BWindow* window = new BWindow(BRect(50, 50, 450, 450), "Save as PDF test",
		B_TITLED_WINDOW, 0);
	TestView* view = new TestView(window->Bounds());
	window->AddChild(view);
	window->Show();

	BPrintJob job("Save as PDF test");
	job.SetSettings(settings);
	job.BeginJob();
	bool canContinue = job.CanContinue();
	for (int32 page = 1; canContinue && page <= 2; page++) {
		window->Lock();
		view->SetPage(page);
		job.DrawView(view, view->Bounds(), B_ORIGIN);
		window->Unlock();
		job.SpoolPage();
		canContinue = job.CanContinue();
	}
	if (canContinue)
		job.CommitJob();
	window->Lock();
	window->Quit();
	return canContinue;
}


static BBitmap*
read_page(BMallocIO& file, int32 page, int32& pageCount)
{
	BMemoryIO input(file.Buffer(), file.BufferLength());
	BMessage extension;
	extension.AddInt32(B_TRANSLATOR_EXT_DOCUMENT_INDEX, page);
	BBitmapStream stream;
	BBitmap* bitmap = NULL;
	if (BTranslatorRoster::Default()->Translate(&input, NULL, &extension,
			&stream, B_TRANSLATOR_BITMAP) != B_OK
		|| stream.DetachBitmap(&bitmap) != B_OK) {
		return NULL;
	}
	extension.FindInt32(B_TRANSLATOR_EXT_DOCUMENT_COUNT, &pageCount);
	return bitmap;
}


/*!	Checks the color at a point of the view, which is at \a offset on a page
	that is \a pageWidth wide.
*/
static bool
has_color(const BBitmap& bitmap, float pageWidth, BPoint offset, float x,
	float y, rgb_color expected)
{
	const float scale = (bitmap.Bounds().Width() + 1) / pageWidth;
	const int32 column = (int32)((x + 0.5 + offset.x) * scale);
	const int32 row = (int32)((y + 0.5 + offset.y) * scale);
	const uint8* pixel = (const uint8*)bitmap.Bits()
		+ row * bitmap.BytesPerRow() + column * 4;
	return abs(pixel[0] - expected.blue) <= 3
		&& abs(pixel[1] - expected.green) <= 3
		&& abs(pixel[2] - expected.red) <= 3;
}


int
main(int argc, char** argv)
{
	BApplication app("application/x-vnd.test-save-as-pdf");

	BDirectory printer;
	if (make_printer(printer) != B_OK) {
		check(false, "make a printer");
		return 1;
	}

	BMessenger server;
	bool active = false;
	BString previous;
	for (int32 i = 0; i < 20 && !active; i++) {
		// the launch_daemon starts it for a messenger
		server = BMessenger(PSRV_SIGNATURE_TYPE);
		BMessage message(PSRV_MAKE_PRINTER_ACTIVE_QUIETLY);
		message.AddString("printer", kPrinter);
		BMessage reply;
		server.SendMessage(&message, &reply, 5000000, 5000000);
		message.what = PSRV_GET_ACTIVE_PRINTER;
		const char* name;
		active = server.SendMessage(&message, &reply, 5000000, 5000000) == B_OK
			&& reply.FindString("printer_name", &name) == B_OK
			&& strcmp(name, kPrinter) == 0;
		if (!active && previous.IsEmpty())
			previous = reply.GetString("printer_name", "");
		if (!active)
			snooze(500000);
	}
	check(active, "the print_server has the printer");
	if (!active)
		return 1;

	BMallocIO file;
	thread_id receiver = spawn_thread(&receive_file, "receiver",
		B_NORMAL_PRIORITY, &file);
	resume_thread(receiver);
	BRect paper;
	BRect printable;
	check(print_pages(server, paper, printable), "print two pages");
	status_t status = B_ERROR;
	check(wait_for_thread_etc(receiver, B_RELATIVE_TIMEOUT, 120000000, &status)
		== B_OK && status == B_OK, "the driver writes a file");

	const char* data = (const char*)file.Buffer();
	const size_t size = file.BufferLength();
	printf("  %zu bytes\n", size);
	check(size > 1000 && memcmp(data, "%PDF-", 5) == 0
		&& std::string(data + size - 32, 32).find("%%EOF")
			!= std::string::npos, "the file is a complete PDF");
	if (argc > 1) {
		BFile copy(argv[1], B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
		copy.Write(data, size);
	}
	check(size < 1000000, "only the used characters are in the file");

	int32 pageCount = 0;
	delete read_page(file, 1, pageCount);
	check(pageCount == 2, "the PDF has two pages");

	BBitmap* page = read_page(file, 2, pageCount);
	check(page != NULL, "the PDF translator draws the second page");
	if (page != NULL) {
		static const struct {
			float		x;
			float		y;
			rgb_color	color;
			const char*	what;
		} kPlaces[] = {
			{ 45, 45, kRed, "filled rectangle" },
			{ 105, 45, kWhite, "inside of a rectangle" },
			{ 80, 45, kRed, "line of a rectangle" },
			{ 165, 45, kGreen, "filled ellipse" },
			{ 225, 45, kWhite, "inside of an ellipse" },
			{ 200, 45, kGreen, "line of an ellipse" },
			{ 290, 45, kGreen, "thick line" },
			{ 45, 115, kBlue, "round rectangle" },
			{ 21, 91, kWhite, "corner of a round rectangle" },
			{ 112, 108, kBlue, "inside of an arc" },
			{ 98, 122, kWhite, "outside of an arc" },
			{ 165, 125, kBlue, "polygon" },
			{ 240, 115, kBlue, "shape" },
			{ 215, 115, kWhite, "next to a shape" },
			{ 285, 115, { 255, 127, 127, 255 }, "transparent rectangle" },
			{ 25, 165, kRed, "bitmap, left top" },
			{ 65, 165, kGreen, "bitmap, right top" },
			{ 25, 205, kBlue, "bitmap, left bottom" },
			{ 100, 180, kGreen, "scaled rectangle" },
			{ 85, 165, kWhite, "next to a scaled rectangle" },
			{ 165, 168, kRed, "rotated rectangle" },
			{ 151, 171, kWhite, "next to a rotated rectangle" },
			{ 212, 185, kBlue, "inside of the clipping" },
			{ 240, 185, kWhite, "outside of the clipping" },
			{ 285, 185, kGreen, "gradient" }
		};
		for (size_t i = 0; i < B_COUNT_OF(kPlaces); i++) {
			BString what;
			what.SetToFormat("%s at (%g, %g)", kPlaces[i].what, kPlaces[i].x,
				kPlaces[i].y);
			check(has_color(*page, paper.Width(), printable.LeftTop(),
				kPlaces[i].x, kPlaces[i].y, kPlaces[i].color), what);
		}
		bool found = false;
		for (float x = 20; x < 69 && !found; x++)
			found = has_color(*page, paper.Width(), printable.LeftTop(), x, 260,
				kBlue);
		check(found, "text on a background");
		delete page;
	}

	BPath path;
	find_directory(B_USER_PRINTERS_DIRECTORY, &path);
	path.Append(kPrinter);
	BMessage message(PSRV_MAKE_PRINTER_ACTIVE_QUIETLY);
	message.AddString("printer", previous);
	server.SendMessage(&message);
	BEntry(path.Path()).Remove();

	printf("%s\n", sFailures == 0 ? "ALL OK" : "FAILED");
	return sFailures == 0 ? 0 : 1;
}
