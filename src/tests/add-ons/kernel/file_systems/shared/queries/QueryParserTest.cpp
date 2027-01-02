/*
 * Copyright 2024, Haiku, Inc. All rights reserved.
 * Distributed under the terms of the MIT License.
 */

#include <stdio.h>

#define DEBUG_QUERY
#define PRINT(expr) printf expr
#define __out(message...) PRINT((message))
#define QUERY_INFORM __out
#define QUERY_FATAL(message...) { fprintf(stderr, message); abort(); }
#define QUERY_D(block) block
#include <file_systems/QueryParser.h>


class Entry;


class Query {
public:
	static	status_t		Create(void* volume, const char* queryString,
								uint32 flags, port_id port, uint32 token,
								Query*& _query);

private:
	struct QueryPolicy;
	friend struct QueryPolicy;
	typedef QueryParser::Query<QueryPolicy> QueryImpl;

private:
							Query();

			status_t		_Init(const char* queryString, uint32 flags,
								port_id port, uint32 token);

private:
			QueryImpl*		fImpl;
};


struct Query::QueryPolicy {
	typedef Query Context;
	typedef ::Entry Entry;
	typedef ::Entry Node;
	typedef void* NodeHolder;

	struct Index {
		Query*		query;

		Index(Context* context)
			:
			query(context)
		{
		}
	};

	struct IndexIterator {
		Entry* entry;
	};

	static const int32 kMaxFileNameLength = B_FILE_NAME_LENGTH;

	// Entry interface

	static ino_t EntryGetParentID(Entry* entry)
	{
		return -1;
	}

	static Node* EntryGetNode(Entry* entry)
	{
		return entry;
	}

	static ino_t EntryGetNodeID(Entry* entry)
	{
		return -1;
	}

	static ssize_t EntryGetName(Entry* entry, void* buffer, size_t bufferSize)
	{
		return B_ERROR;
	}

	static const char* EntryGetNameNoCopy(NodeHolder& holder, Entry* entry)
	{
		return NULL;
	}

	// Index interface

	static status_t IndexSetTo(Index& index, const char* attribute)
	{
		return B_ERROR;
	}

	static void IndexUnset(Index& index)
	{
	}

	static int32 IndexGetSize(Index& index)
	{
		return 0;
	}

	static type_code IndexGetType(Index& index)
	{
		return 0;
	}

	static int32 IndexGetKeySize(Index& index)
	{
		return 0;
	}

	static IndexIterator* IndexCreateIterator(Index& index)
	{
		return NULL;
	}

	// IndexIterator interface

	static void IndexIteratorDelete(IndexIterator* indexIterator)
	{
		delete indexIterator;
	}

	static status_t IndexIteratorFind(IndexIterator* indexIterator,
		const void* value, size_t size)
	{
		return B_ERROR;
	}

	static status_t IndexIteratorFetchNextEntry(IndexIterator* indexIterator,
		void* value, size_t* _valueLength, size_t bufferSize, size_t* duplicate)
	{
		return B_ERROR;
	}

	static status_t IndexIteratorGetEntry(Context* context, IndexIterator* indexIterator,
		NodeHolder& holder, Entry** _entry)
	{
		*_entry = indexIterator->entry;
		return B_OK;
	}

	static void IndexIteratorSkipDuplicates(IndexIterator* indexIterator)
	{
	}

	static void IndexIteratorSuspend(IndexIterator* indexIterator)
	{
	}

	static void IndexIteratorResume(IndexIterator* indexIterator)
	{
	}

	// Node interface

	static const off_t NodeGetSize(Node* node)
	{
		return 0;
	}

	static time_t NodeGetLastModifiedTime(Node* node)
	{
		return 0;
	}

	static status_t NodeGetAttribute(NodeHolder& nodeHolder, Node* node,
		const char* attribute, void* buffer, size_t* _size, int32* _type)
	{
		return B_ERROR;
	}

	static Entry* NodeGetFirstReferrer(Node* node)
	{
		return node;
	}

	static Entry* NodeGetNextReferrer(Node* node, Entry* entry)
	{
		return NULL;
	}

	// Volume interface

	static dev_t ContextGetVolumeID(Context* context)
	{
		return 0;
	}
};


/*static*/ status_t
Query::Create(void* volume, const char* queryString, uint32 flags,
	port_id port, uint32 token, Query*& _query)
{
	Query* query = new(std::nothrow) Query();
	if (query == NULL)
		return B_NO_MEMORY;

	status_t error = query->_Init(queryString, flags, port, token);
	if (error != B_OK) {
		delete query;
		return error;
	}

	_query = query;
	return B_OK;
}


Query::Query()
	:
	fImpl(NULL)
{
}


status_t
Query::_Init(const char* queryString, uint32 flags, port_id port, uint32 token)
{
	status_t error = QueryImpl::Create(this, queryString, flags, port, token,
		fImpl);
	if (error != B_OK)
		return error;

	return B_OK;
}


static int gTestFailures = 0;


static void
checkCompare(const char* what, uint32 type, const void* key1, size_t length1,
	const void* key2, size_t length2, int expected)
{
	int result = QueryParser::compareKeys(type, key1, length1, key2, length2);
	int sign = result < 0 ? -1 : result > 0 ? 1 : 0;
	if (sign != expected) {
		printf("FAIL: %s: compareKeys() == %d, expected sign %d\n", what,
			result, expected);
		gTestFailures++;
	}
}


/*!	Tests that fixed-size keys longer than the index type are still
	compared by their leading value, as BFS trees written before the
	length validation was tightened depend on that ordering (renkuos
	issue #1308: MAIL:when is an int32 index holding 8-byte time_t keys).
*/
static void
testCompareKeys()
{
	// int32 index type, keys stored as 8-byte time_t values
	int64 bigA = 255;
	int64 bigB = 256;
	checkCompare("int32 type, two 8-byte keys, 256 > 255",
		B_INT32_TYPE, &bigB, sizeof(bigB), &bigA, sizeof(bigA), 1);
	checkCompare("int32 type, two 8-byte keys, 255 < 256",
		B_INT32_TYPE, &bigA, sizeof(bigA), &bigB, sizeof(bigB), -1);
	checkCompare("int32 type, two equal 8-byte keys",
		B_INT32_TYPE, &bigA, sizeof(bigA), &bigA, sizeof(bigA), 0);

	// an int32 query constant against an 8-byte tree key
	int32 small = 255;
	checkCompare("int32 type, 8-byte key 256 vs 4-byte key 255",
		B_INT32_TYPE, &bigB, sizeof(bigB), &small, sizeof(small), 1);
	checkCompare("int32 type, 4-byte key 255 vs 8-byte key 256",
		B_INT32_TYPE, &small, sizeof(small), &bigB, sizeof(bigB), -1);

	// negative numbers still order numerically, not bytewise
	int64 negative = -1;
	int64 positive = 1;
	checkCompare("int32 type, two 8-byte keys, 1 > -1",
		B_INT32_TYPE, &positive, sizeof(positive), &negative,
		sizeof(negative), 1);
	checkCompare("int32 type, two 8-byte keys, -1 < 1",
		B_INT32_TYPE, &negative, sizeof(negative), &positive,
		sizeof(positive), -1);

	// exact-size keys keep their numeric comparison
	int32 intA = 255;
	int32 intB = 256;
	checkCompare("int32 type, two 4-byte keys, 256 > 255",
		B_INT32_TYPE, &intB, sizeof(intB), &intA, sizeof(intA), 1);

	// a key shorter than the type falls back to the byte comparison
	uint8 shortKey[2] = {0, 0};
	int32 one = 1;
	if (QueryParser::compareKeys(B_INT32_TYPE, shortKey, sizeof(shortKey),
			&one, sizeof(one)) >= 0) {
		printf("FAIL: short key must not compare as a number\n");
		gTestFailures++;
	}

	// int64 type with exact keys is unaffected
	int64 longA = 255;
	int64 longB = 256;
	checkCompare("int64 type, two 8-byte keys, 256 > 255",
		B_INT64_TYPE, &longB, sizeof(longB), &longA, sizeof(longA), 1);

	// double type with exact keys is unaffected
	double doubleA = 1.5;
	double doubleB = 2.5;
	checkCompare("double type, 2.5 > 1.5",
		B_DOUBLE_TYPE, &doubleB, sizeof(doubleB), &doubleA, sizeof(doubleA),
		1);
	checkCompare("double type, equal keys",
		B_DOUBLE_TYPE, &doubleA, sizeof(doubleA), &doubleA, sizeof(doubleA),
		0);

	// strings are unaffected
	const char* stringA = "alpha";
	const char* stringB = "beta";
	checkCompare("string type, beta > alpha",
		B_STRING_TYPE, stringB, strlen(stringB) + 1, stringA,
		strlen(stringA) + 1, 1);

	if (gTestFailures == 0)
		printf("compareKeys tests passed\n");
}


static void
checkMatch(const char* pattern, const char* string, size_t length,
	bool expected)
{
	// The copy ends with the string, so that AddressSanitizer notices when more
	// than that is read.
	char* copy = (char*)malloc(length);
	memcpy(copy, string, length);
	bool matched = QueryParser::matchString(pattern, copy, length)
		== QueryParser::MATCH_OK;
	free(copy);

	if (matched != expected) {
		printf("FAIL: pattern \"%s\", string \"%.*s\" (%d bytes): %s\n", pattern,
			(int)length, string, (int)length,
			matched ? "matches" : "doesn't match");
		gTestFailures++;
	}
}


/*!	Tests that a pattern is only compared with the given length of a string:
	attribute values don't need to be null-terminated.
*/
static void
testMatchString()
{
	static const struct {
		const char*	pattern;
		const char*	string;
		size_t		length;
		bool		matches;
	} kTests[] = {
		{"*foo*", "a foo b", 7, true},
		{"*foo", "a foo", 5, true},
		{"*foo", "a foo", 4, false},
		{"foo*", "foo", 3, true},
		{"foo*", "foo", 2, false},
		{"fo?", "foo", 3, true},
		{"fo?", "foo", 2, false},
		{"foo", "foobar", 3, true},
		{"foo", "foobar", 4, false},
		{"*?", "f", 1, false},
			// "*" wants a character of its own if a "?" follows
		{"*?", "fo", 2, true},
		{"*bar", "foobar", 5, false},
		{"fo[a-z]", "foo", 3, true},
		{"fo[a-z]", "foo", 2, false},
		{"fo[!a-z]", "foo", 3, false},
		// a null byte still ends the string
		{"foo", "foo\0bar", 7, true},
		{"*bar", "foo\0bar", 7, false},
		{"foo", "foo", 4, true},
		// UTF-8 characters, also cut off ones
		{"a?", "a\xc3\xa4", 3, true},
		{"a?", "a\xc3\xa4", 2, true},
		{"a?", "a\xe2\x82\xac", 3, false},
		{"a[\xc3\xa4]", "a\xc3\xa4", 3, true},
		{"a[\xc3\xa4]", "a\xc3\xa4", 2, false},
		{"a?", "a\xf0", 2, true},
		// nothing at all
		{"*", "", 0, true},
		{"?", "", 0, false},
		{"*?", "", 0, false},
		{"[a]", "", 0, false}
	};

	int failures = gTestFailures;
	for (size_t i = 0; i < sizeof(kTests) / sizeof(kTests[0]); i++) {
		checkMatch(kTests[i].pattern, kTests[i].string, kTests[i].length,
			kTests[i].matches);
	}

	if (gTestFailures == failures)
		printf("matchString tests passed\n");
}


int
main(int argc, char* argv[])
{
	testCompareKeys();
	testMatchString();

	for (int i = 1; i < argc; i++) {
		Query* query;
		status_t error = Query::Create(NULL, argv[i], 0, 0, 0, query);
		if (error != B_OK) {
			fprintf(stderr, "Error creating query %d: %s\n", i - 1, strerror(error));
			continue;
		}
		delete query;
	}

	return gTestFailures == 0 ? 0 : 1;
}
