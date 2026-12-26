/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * SPDX-License-Identifier: MIT
 */


#include <string.h>

#include <string>

#include <Message.h>

#include <MessageAdapter.h>
#include <MessagePrivate.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>


typedef BMessage::message_header message_header;
typedef BMessage::field_header field_header;


// A flattened native message with two fields, "name" (a string) and
// "count" (an int32), to be broken in different ways.
struct NativeBuffer {
	std::string	data;

	NativeBuffer()
	{
		BMessage message('corr');
		message.AddString("name", "value");
		message.AddInt32("count", 7);
		data.resize(message.FlattenedSize());
		message.Flatten(&data[0], data.size());
	}

	message_header* Header()
	{
		return (message_header*)&data[0];
	}

	field_header* Field(int32 index)
	{
		return (field_header*)&data[sizeof(message_header)] + index;
	}

	char* FieldData()
	{
		return &data[sizeof(message_header)
			+ Header()->field_count * sizeof(field_header)];
	}
};


static void
BreakOffset(NativeBuffer& buffer)
{
	buffer.Field(1)->offset += 100;
}


static void
OverlapFields(NativeBuffer& buffer)
{
	buffer.Field(1)->offset = 0;
}


static void
NameWithoutNul(NativeBuffer& buffer)
{
	field_header* field = buffer.Field(0);
	buffer.FieldData()[field->offset + field->name_length - 1] = 'x';
}


static void
StringWithoutNul(NativeBuffer& buffer)
{
	field_header* field = buffer.Field(0);
	buffer.FieldData()[field->offset + field->name_length
		+ field->data_size - 1] = 'x';
}


static void
TooManyFields(NativeBuffer& buffer)
{
	buffer.Header()->field_count = 1000;
}


static void
TooMuchData(NativeBuffer& buffer)
{
	buffer.Header()->data_size += 1000;
}


static void
FieldDataTooLarge(NativeBuffer& buffer)
{
	buffer.Field(1)->data_size += 1000;
}


static void
HashIndexOutOfRange(NativeBuffer& buffer)
{
	buffer.Header()->hash_table[0] = 50;
}


static void
HashChainLoops(NativeBuffer& buffer)
{
	buffer.Field(0)->next_field = 0;
}


static void
Truncate(NativeBuffer& buffer)
{
	buffer.data.resize(buffer.data.size() - 1);
}


template<typename Type>
static void
Append(std::string& data, Type value)
{
	data.append((const char*)&value, sizeof(value));
}


// An R5 message with an int32 field "first", and a string field "second"
// whose item says it is \a itemSize bytes long; it has 4 bytes.
static std::string
R5Buffer(int32 itemSize)
{
	std::string data;
	Append<uint32>(data, MESSAGE_FORMAT_R5);
	Append<uint32>(data, 0);
		// checksum
	Append<int32>(data, 0);
		// flattened size, not needed
	Append<int32>(data, 'corr');
	Append<uint8>(data, 0x01);
		// R5_MESSAGE_FLAG_VALID

	// valid, mini data, fixed size, single item
	Append<uint8>(data, 0x01 | 0x02 | 0x04 | 0x08);
	Append<uint32>(data, B_INT32_TYPE);
	Append<uint8>(data, 4);
	Append<uint8>(data, 5);
	data.append("first", 5);
	Append<int32>(data, 7);

	// valid, mini data, single item
	Append<uint8>(data, 0x01 | 0x02 | 0x08);
	Append<uint32>(data, B_STRING_TYPE);
	Append<uint8>(data, 8);
	Append<uint8>(data, 6);
	data.append("second", 6);
	Append<int32>(data, itemSize);
	data.append("ab\0", 4);

	Append<uint8>(data, 0);
	return data;
}


class MessageUnflattenTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(MessageUnflattenTest);
	CPPUNIT_TEST(Unflatten_Valid_Succeeds);
	CPPUNIT_TEST(Unflatten_Corrupt_FailsEmpty);
	CPPUNIT_TEST_SUITE_END();

	// Unflattens \a data, and checks that it fails and leaves no field
	// behind.
	void _CheckFailsEmpty(const char* name, const std::string& data)
	{
		BMessage message;
		status_t status = message.Unflatten(data.data(), data.size());
		CPPUNIT_ASSERT_MESSAGE(std::string(name) + ": unflattened",
			status != B_OK);
		CPPUNIT_ASSERT_MESSAGE(std::string(name) + ": not empty",
			message.CountNames(B_ANY_TYPE) == 0 && message.IsEmpty());
	}

public:
	void Unflatten_Valid_Succeeds()
	{
		// the buffers below are broken from these
		NativeBuffer native;
		BMessage message;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			message.Unflatten(native.data.data(), native.data.size()));
		CPPUNIT_ASSERT_EQUAL(std::string("value"),
			std::string(message.GetString("name", "")));
		CPPUNIT_ASSERT_EQUAL((int32)7, message.GetInt32("count", 0));

		std::string r5 = R5Buffer(3);
		CPPUNIT_ASSERT_EQUAL(B_OK, message.Unflatten(r5.data(), r5.size()));
		CPPUNIT_ASSERT_EQUAL((int32)7, message.GetInt32("first", 0));
		CPPUNIT_ASSERT_EQUAL(std::string("ab"),
			std::string(message.GetString("second", "")));
	}

	void Unflatten_Corrupt_FailsEmpty()
	{
		static const struct {
			const char*	name;
			void		(*breakIt)(NativeBuffer& buffer);
		} kNativeCases[] = {
			{ "offset past the data", BreakOffset },
			{ "overlapping fields", OverlapFields },
			{ "name without NUL", NameWithoutNul },
			{ "string without NUL", StringWithoutNul },
			{ "field_count larger than the buffer", TooManyFields },
			{ "data_size larger than the buffer", TooMuchData },
			{ "field data_size larger than the data", FieldDataTooLarge },
			{ "hash table index out of range", HashIndexOutOfRange },
			{ "hash chain loops", HashChainLoops },
			{ "truncated", Truncate },
		};

		for (size_t i = 0; i < sizeof(kNativeCases) / sizeof(kNativeCases[0]);
				i++) {
			NativeBuffer buffer;
			kNativeCases[i].breakIt(buffer);
			_CheckFailsEmpty(kNativeCases[i].name, buffer.data);
		}

		_CheckFailsEmpty("R5 with a bad second field", R5Buffer(100));
		_CheckFailsEmpty("R5 with a negative item size", R5Buffer(-1));
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(MessageUnflattenTest,
	getTestSuiteName());
