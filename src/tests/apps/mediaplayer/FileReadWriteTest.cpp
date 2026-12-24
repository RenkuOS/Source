/*
 * Copyright 2026 Haiku, Inc.
 * Distributed under the terms of the MIT License.
 */


#include <String.h>
#include <StringList.h>
#include <Entry.h>
#include <FindDirectory.h>
#include <Path.h>
#include <File.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include "FileReadWrite.h"


class FileReadWriteTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(FileReadWriteTest);
	CPPUNIT_TEST(ReadFile_WithMultipleLines);
	CPPUNIT_TEST(ReadFile_WithoutAnyNewLines);
	CPPUNIT_TEST(ReadFile_WithLinesLongerThanBufferSize);
	CPPUNIT_TEST(ReadFile_WithEmptyLines);
	CPPUNIT_TEST(Read_EmptyFile);
	CPPUNIT_TEST(ReadFile_WithCRLFLineEndings);
	CPPUNIT_TEST(ReadFile_WithByteOrderMark);
	CPPUNIT_TEST(ReadFile_WithOnlyByteOrderMark);
	CPPUNIT_TEST(ReadFile_WithLastLineWithoutLineEnding);
	CPPUNIT_TEST(ReadFile_WithCRLFAcrossBufferBoundary);
	CPPUNIT_TEST_SUITE_END();

	// Writes \a input to a file and reads it back line by line into \a lines.
	// Next() returns every line without its line ending, including a last
	// line that has none.
	void _TestReadGeneric(BString input, BStringList& lines) {
		// use current folder if can't find temp directory
		BPath path;
		if (find_directory(B_SYSTEM_TEMP_DIRECTORY, &path) != B_NO_ERROR)
			path = "./";

		// generate the test file
		BFile fWrite;
		BString fPath(path.Path());
		fPath << "TempTestFile" << system_time() << ".txt";

		fWrite.SetTo(fPath, B_CREATE_FILE | B_ERASE_FILE | B_WRITE_ONLY);
		fWrite.Write(input, input.Length());

		// reading file's contents then comparing it to the real data
		BFile fRead(fPath, B_READ_ONLY);
		FileReadWrite reader(&fRead);
		BString line;

		while (reader.Next(line)) {
			lines.Add(line);
			line.Truncate(0);
		}

		BEntry entry(fPath);
		entry.Remove();
	}

	void _TestLines(BString input, const char* const* expected, int32 count) {
		BStringList lines;
		_TestReadGeneric(input, lines);

		CPPUNIT_ASSERT_EQUAL(count, lines.CountStrings());
		for (int32 i = 0; i < count; i++)
			CPPUNIT_ASSERT_EQUAL(BString(expected[i]), lines.StringAt(i));
	}

public:
	void Read_EmptyFile()
	{
		_TestLines("", NULL, 0);
	}

	void ReadFile_WithEmptyLines()
	{
		const char* const expected[]
			= { "Line 1", "", "Line2", "", "", "Line3", "" };
		_TestLines("Line 1\n\nLine2\n\n\nLine3\n\n", expected, 7);
	}

	void ReadFile_WithoutAnyNewLines()
	{
		const char* const expected[] = { "Line 1" };
		_TestLines("Line 1", expected, 1);
	}

	void ReadFile_WithLinesLongerThanBufferSize()
	{
		BString content;
		BString lines[2];
		int32 high = 8192, low = 4096;
		for (int32 i = 0; i < 2; i++) {
			int32 randomLength = rand() % (high - low + 1) + low;
			lines[i].SetTo('a', randomLength);
			content += lines[i];
			content += '\n';
		}

		const char* const expected[] = { lines[0].String(), lines[1].String() };
		_TestLines(content, expected, 2);
	}

	void ReadFile_WithMultipleLines()
	{
		const char* const expected[] = { "Line 1", "Line 2", "Line 3" };
		_TestLines("Line 1\nLine 2\nLine 3\n", expected, 3);
	}

	void ReadFile_WithCRLFLineEndings()
	{
		const char* const expected[] = { "Line 1", "", "Line 2", "Line 3" };
		_TestLines("Line 1\r\n\r\nLine 2\r\nLine 3\r", expected, 4);
	}

	void ReadFile_WithByteOrderMark()
	{
		const char* const expected[] = { "#EXTM3U", "song.mp3" };
		_TestLines("\xEF\xBB\xBF#EXTM3U\nsong.mp3\n", expected, 2);
	}

	void ReadFile_WithOnlyByteOrderMark()
	{
		_TestLines("\xEF\xBB\xBF", NULL, 0);
	}

	void ReadFile_WithLastLineWithoutLineEnding()
	{
		const char* const expected[] = { "Line 1", "Line 2" };
		_TestLines("Line 1\nLine 2", expected, 2);
	}

	void ReadFile_WithCRLFAcrossBufferBoundary()
	{
		// FileReadWrite reads 4096 bytes at a time: the '\r' is the last byte
		// of the first read, the '\n' the first byte of the second.
		BString first;
		first.SetTo('a', 4095);
		BString content(first);
		content << "\r\nLine 2\r\n";

		const char* const expected[] = { first.String(), "Line 2" };
		_TestLines(content, expected, 2);
	}
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(FileReadWriteTest, getTestSuiteName());
