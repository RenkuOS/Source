/*
 * Copyright 2026, RenkuOS contributors.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */

/*!	Regression test for Haiku ticket #19661: starting to edit an attribute
	shown as "rating" or "checkbox" crashed Tracker when the column was too
	narrow for the value: SetupEditing() formats the value without a view,
	and truncating it then used the missing view.

	The test sets up the editing of such attributes of a file the way
	Tracker's BTextWidget::StartEdit() does, for narrow and wide columns,
	and checks the text the editor gets.

	Usage: AttributeEditNarrowColumnTest <scratch dir>
*/


#include <stdio.h>
#include <string.h>

#include <Application.h>
#include <Entry.h>
#include <File.h>
#include <String.h>
#include <TextView.h>
#include <TypeConstants.h>

#include "Model.h"
#include "ViewState.h"
#include "WidgetAttributeText.h"


using namespace BPrivate;


static int sFailures = 0;


static void
check(bool condition, const char* what)
{
	printf("  %s: %s\n", condition ? "ok  " : "FAIL", what);
	if (!condition)
		sFailures++;
	fflush(stdout);
}


static void
test_column(const Model& model, const char* displayAs, const char* attribute,
	float width, const char* expected)
{
	BColumn column(displayAs, width, B_ALIGN_LEFT, attribute, B_INT8_TYPE,
		displayAs, false, true);
	WidgetAttributeText* text
		= WidgetAttributeText::NewWidgetText(&model, &column, NULL);
	BTextView textView(BRect(0, 0, 100, 20), "edit", BRect(0, 0, 100, 20),
		B_FOLLOW_NONE);

	printf("%s column, width %g\n", displayAs, width);
	fflush(stdout);
	text->SetupEditing(&textView);

	BString what;
	what.SetToFormat("the editor shows \"%s\" (got \"%s\")", expected,
		textView.Text());
	check(strcmp(textView.Text(), expected) == 0, what.String());
	delete text;
}


int
main(int argc, char** argv)
{
	if (argc != 2) {
		fprintf(stderr, "Usage: %s <scratch dir>\n", argv[0]);
		return 2;
	}

	BApplication app("application/x-vnd.RenkuOS-AttributeEditNarrowColumnTest");

	BString path(argv[1]);
	path << "/person";
	BFile file(path.String(), B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
	int8 rating = 6;
	int8 checked = 1;
	if (file.InitCheck() != B_OK
		|| file.WriteAttr("test:rating", B_INT8_TYPE, 0, &rating, 1) != 1
		|| file.WriteAttr("test:check", B_INT8_TYPE, 0, &checked, 1) != 1) {
		fprintf(stderr, "cannot create %s\n", path.String());
		return 2;
	}
	file.Unset();

	BEntry entry(path.String());
	Model model(&entry);
	if (model.InitCheck() != B_OK) {
		fprintf(stderr, "no model for %s\n", path.String());
		return 2;
	}

	test_column(model, "rating", "test:rating", 200, "6");
	test_column(model, "checkbox", "test:check", 200, "1");
	// Columns too narrow for the value (the ticket).
	test_column(model, "rating", "test:rating", 4, "6");
	test_column(model, "checkbox", "test:check", 2, "1");

	printf("%d failure(s)\n", sFailures);
	return sFailures == 0 ? 0 : 1;
}
