/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include "PropertyUnflattenTest.h"

#include <AppDefs.h>
#include <Message.h>
#include <ByteOrder.h>
#include <DataIO.h>
#include <OS.h>
#include <PropertyInfo.h>

#include <TestUtils.h>


// Builds flattened BPropertyInfo data in host byte order.
class FlatBuilder {
public:
	FlatBuilder(int32 propertyCount, int32 flags)
	{
		char endian = B_HOST_IS_BENDIAN;
		fData.Write(&endian, sizeof(endian));
		Int32(propertyCount);
		Int32(flags);
	}

	FlatBuilder& Int32(int32 value)
	{
		fData.Write(&value, sizeof(value));
		return *this;
	}

	FlatBuilder& Int16(int16 value)
	{
		fData.Write(&value, sizeof(value));
		return *this;
	}

	FlatBuilder& String(const char* string, bool terminate = true)
	{
		fData.Write(string, strlen(string) + (terminate ? 1 : 0));
		return *this;
	}

	// name, usage, extra data
	FlatBuilder& PropertyHead()
	{
		return String("prop").String("usage").Int32(0);
	}

	status_t Unflatten(BPropertyInfo& info)
	{
		return info.Unflatten(B_PROPERTY_INFO_TYPE, fData.Buffer(),
			fData.BufferLength());
	}

	const void* Buffer() const { return fData.Buffer(); }
	size_t Length() const { return fData.BufferLength(); }

private:
	BMallocIO	fData;
};


static size_t
team_memory()
{
	size_t size = 0;
	ssize_t cookie = 0;
	area_info info;
	while (get_next_area_info(B_CURRENT_TEAM, &cookie, &info) == B_OK)
		size += info.ram_size;
	return size;
}


PropertyUnflattenTest::PropertyUnflattenTest(std::string name)
	:
	TestCase(name)
{
}


void
PropertyUnflattenTest::TooManyCommands()
{
	// property_info has room for 10 commands
	FlatBuilder flat(1, 1);
	flat.PropertyHead();
	for (int32 i = 0; i < 11; i++)
		flat.Int32(B_GET_PROPERTY);
	flat.Int32(0);
	flat.Int32(B_DIRECT_SPECIFIER).Int32(0);
	flat.Int32(0).Int32(0);
		// no types, no compound types

	BPropertyInfo info;
	CHK(flat.Unflatten(info) == B_BAD_DATA);
	CHK(info.Properties() == NULL);
	CHK(info.CountProperties() == 0);
}


void
PropertyUnflattenTest::TooManyCompoundTypes()
{
	// property_info has room for 3 compound types
	FlatBuilder flat(1, 1);
	flat.PropertyHead();
	flat.Int32(B_GET_PROPERTY).Int32(0);
	flat.Int32(B_DIRECT_SPECIFIER).Int32(0);
	flat.Int32(0);
		// no types
	for (int32 i = 0; i < 4; i++)
		flat.String("field").Int32(B_INT32_TYPE).Int32(0);
	flat.Int32(0);

	BPropertyInfo info;
	CHK(flat.Unflatten(info) == B_BAD_DATA);
	CHK(info.Properties() == NULL);
}


void
PropertyUnflattenTest::NegativeValueCount()
{
	FlatBuilder flat(0, 2);
	flat.Int16(-1);

	BPropertyInfo info;
	CHK(flat.Unflatten(info) == B_BAD_DATA);
	CHK(info.Values() == NULL);
	CHK(info.CountValues() == 0);
}


void
PropertyUnflattenTest::ForgetsArraysItDoesNotOwn()
{
	static property_info properties[] = {
		{ "prop", { B_GET_PROPERTY, 0 }, { B_DIRECT_SPECIFIER, 0 }, "usage",
			0, {}, {}, {} },
		{ 0 }
	};

	// values only
	FlatBuilder flat(0, 2);
	flat.Int16(1);
	flat.Int32(B_COMMAND_KIND).Int32(B_GET_PROPERTY).String("value")
		.String("usage").Int32(0);

	BPropertyInfo info(properties);
	CHK(info.CountProperties() == 1);
	CHK(flat.Unflatten(info) == B_OK);
	CHK(info.Properties() == NULL);
	CHK(info.CountProperties() == 0);
	CHK(info.CountValues() == 1);
	CHK(strcmp(info.Values()[0].name, "value") == 0);
}


void
PropertyUnflattenTest::DoesNotLeak()
{
	static property_info properties[] = {
		{ "prop", { B_GET_PROPERTY, 0 }, { B_DIRECT_SPECIFIER, 0 }, "usage",
			0, { B_INT32_TYPE }, {}, {} },
		{ 0 }
	};
	BPropertyInfo source(properties);
	ssize_t size = source.FlattenedSize();
	char* buffer = new char[size];
	CHK(source.Flatten(buffer, size) == B_OK);

	BPropertyInfo info;
	CHK(info.Unflatten(B_PROPERTY_INFO_TYPE, buffer, size) == B_OK);
	size_t before = team_memory();
	for (int32 i = 0; i < 20000; i++)
		info.Unflatten(B_PROPERTY_INFO_TYPE, buffer, size);
	size_t after = team_memory();
	delete[] buffer;

	// one property_info alone is more than 400 bytes: leaking each copy
	// would take more than 8 MB
	CHK(after < before + 4 * 1024 * 1024);
	CHK(info.CountProperties() == 1);
	CHK(strcmp(info.Properties()[0].name, "prop") == 0);
}


void
PropertyUnflattenTest::TruncatedList()
{
	// the command list ends with the buffer, without its terminating 0
	FlatBuilder flat(1, 1);
	flat.PropertyHead();
	flat.Int32(B_GET_PROPERTY);

	BPropertyInfo info;
	CHK(flat.Unflatten(info) == B_BAD_DATA);
	CHK(info.Properties() == NULL);
}


void
PropertyUnflattenTest::UnterminatedString()
{
	FlatBuilder flat(1, 1);
	flat.String("prop", false);

	// copy it to the end of a page, so that reading past it faults
	void* address;
	area_id area = create_area("unflatten test", &address, B_ANY_ADDRESS,
		B_PAGE_SIZE, B_FULL_LOCK, B_READ_AREA | B_WRITE_AREA);
	CHK(area >= 0);
	char* start = (char*)address + B_PAGE_SIZE - flat.Length();
	memcpy(start, flat.Buffer(), flat.Length());

	BPropertyInfo info;
	CHK(info.Unflatten(B_PROPERTY_INFO_TYPE, start, flat.Length())
		== B_BAD_DATA);
	CHK(info.Properties() == NULL);

	delete_area(area);
}


void
PropertyUnflattenTest::HugePropertyCount()
{
	FlatBuilder flat(0x10000000, 1);
	flat.PropertyHead();

	BPropertyInfo info;
	CHK(flat.Unflatten(info) == B_BAD_DATA);
	CHK(info.Properties() == NULL);
	CHK(info.CountProperties() == 0);
}


Test*
PropertyUnflattenTest::Suite()
{
	TestSuite* suite = new TestSuite("PropertyUnflattenTest");

	// The tests that crash or hang the old code come last.
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest, TooManyCommands);
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest,
		TooManyCompoundTypes);
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest, NegativeValueCount);
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest,
		ForgetsArraysItDoesNotOwn);
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest, DoesNotLeak);
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest, TruncatedList);
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest, UnterminatedString);
	ADD_TEST4(BPropertyInfo, suite, PropertyUnflattenTest, HugePropertyCount);

	return suite;
}
