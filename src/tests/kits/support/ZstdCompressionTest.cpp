/*
 * Copyright 2026, Ian Dumych, idumych@gmail.com.
 * Distributed under the terms of the MIT License.
 * SPDX-License-Identifier: MIT
 */


#include <ZstdCompressionAlgorithm.h>

#include <DataIO.h>

#include <TestSuiteAddon.h>
#include <cppunit/TestFixture.h>
#include <cppunit/extensions/HelperMacros.h>

#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>


static const size_t kDataSize = 100000;


static void
fill(char* buffer, size_t size)
{
	// compressible, but not trivially so
	uint32 seed = 1;
	for (size_t i = 0; i < size; i++) {
		seed = seed * 1103515245 + 12345;
		buffer[i] = 'a' + (seed >> 16) % 8;
	}
}


class ZstdCompressionTest : public CppUnit::TestFixture {
	CPPUNIT_TEST_SUITE(ZstdCompressionTest);
	CPPUNIT_TEST(OutputStream_Flush_EndsFrame);
	CPPUNIT_TEST(OutputStream_FlushTwice_AddsNothing);
	CPPUNIT_TEST(OutputStream_Empty_WritesValidFrame);
	CPPUNIT_TEST(InputStream_Compress_EndsFrame);
	CPPUNIT_TEST(InputStream_RoundTrip_ReturnsData);
	CPPUNIT_TEST(InputStream_Truncated_ReturnsBadData);
	CPPUNIT_TEST(OutputStream_Truncated_FlushReturnsBadData);
	CPPUNIT_TEST_SUITE_END();

public:
	void setUp()
	{
		fData = (char*)malloc(kDataSize);
		fill(fData, kDataSize);
	}

	void tearDown()
	{
		free(fData);
	}

	void OutputStream_Flush_EndsFrame()
	{
		BMallocIO compressed;
		_CompressWithOutputStream(compressed, fData, kDataSize);
		_CheckFrame(compressed, fData, kDataSize);
	}

	void OutputStream_FlushTwice_AddsNothing()
	{
		BMallocIO compressed;
		BDataIO* stream;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			fAlgorithm.CreateCompressingOutputStream(&compressed, NULL,
				stream));
		CPPUNIT_ASSERT_EQUAL(B_OK, stream->WriteExactly(fData, kDataSize));
		CPPUNIT_ASSERT_EQUAL(B_OK, stream->Flush());
		size_t size = compressed.BufferLength();
		CPPUNIT_ASSERT_EQUAL(B_OK, stream->Flush());
		delete stream;

		CPPUNIT_ASSERT_EQUAL(size, compressed.BufferLength());
		_CheckFrame(compressed, fData, kDataSize);
	}

	void OutputStream_Empty_WritesValidFrame()
	{
		BMallocIO compressed;
		_CompressWithOutputStream(compressed, NULL, 0);
		CPPUNIT_ASSERT(compressed.BufferLength() > 0);
		_CheckFrame(compressed, NULL, 0);
	}

	void InputStream_Compress_EndsFrame()
	{
		BMemoryIO input(fData, kDataSize);
		BDataIO* stream;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			fAlgorithm.CreateCompressingInputStream(&input, NULL, stream));

		BMallocIO compressed;
		char buffer[4096];
		ssize_t bytesRead;
		while ((bytesRead = stream->Read(buffer, sizeof(buffer))) > 0)
			compressed.Write(buffer, bytesRead);
		delete stream;
		CPPUNIT_ASSERT_EQUAL((ssize_t)0, bytesRead);

		_CheckFrame(compressed, fData, kDataSize);
	}

	void InputStream_RoundTrip_ReturnsData()
	{
		BMallocIO compressed;
		_CompressWithOutputStream(compressed, fData, kDataSize);

		BMallocIO decompressed;
		ssize_t result = _DecompressWithInputStream(compressed.Buffer(),
			compressed.BufferLength(), decompressed);
		CPPUNIT_ASSERT_EQUAL((ssize_t)0, result);
		CPPUNIT_ASSERT_EQUAL(kDataSize, decompressed.BufferLength());
		CPPUNIT_ASSERT(memcmp(decompressed.Buffer(), fData, kDataSize) == 0);
	}

	void InputStream_Truncated_ReturnsBadData()
	{
		BMallocIO compressed;
		_CompressWithOutputStream(compressed, fData, kDataSize);

		BMallocIO decompressed;
		ssize_t result = _DecompressWithInputStream(compressed.Buffer(),
			compressed.BufferLength() / 2, decompressed);
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_BAD_DATA, result);

		// only the last byte missing
		decompressed.SetSize(0);
		decompressed.Seek(0, SEEK_SET);
		result = _DecompressWithInputStream(compressed.Buffer(),
			compressed.BufferLength() - 1, decompressed);
		CPPUNIT_ASSERT_EQUAL((ssize_t)B_BAD_DATA, result);
	}

	void OutputStream_Truncated_FlushReturnsBadData()
	{
		BMallocIO compressed;
		_CompressWithOutputStream(compressed, fData, kDataSize);

		BMallocIO decompressed;
		BDataIO* stream;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			fAlgorithm.CreateDecompressingOutputStream(&decompressed, NULL,
				stream));
		CPPUNIT_ASSERT_EQUAL(B_OK, stream->WriteExactly(compressed.Buffer(),
			compressed.BufferLength() / 2));
		CPPUNIT_ASSERT_EQUAL(B_BAD_DATA, stream->Flush());
		delete stream;

		// and the complete data is fine
		decompressed.SetSize(0);
		decompressed.Seek(0, SEEK_SET);
		CPPUNIT_ASSERT_EQUAL(B_OK,
			fAlgorithm.CreateDecompressingOutputStream(&decompressed, NULL,
				stream));
		CPPUNIT_ASSERT_EQUAL(B_OK, stream->WriteExactly(compressed.Buffer(),
			compressed.BufferLength()));
		CPPUNIT_ASSERT_EQUAL(B_OK, stream->Flush());
		delete stream;
		CPPUNIT_ASSERT_EQUAL(kDataSize, decompressed.BufferLength());
		CPPUNIT_ASSERT(memcmp(decompressed.Buffer(), fData, kDataSize) == 0);
	}

private:
	void _CompressWithOutputStream(BMallocIO& compressed, const char* data,
		size_t size)
	{
		BDataIO* stream;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			fAlgorithm.CreateCompressingOutputStream(&compressed, NULL,
				stream));
		if (size > 0)
			CPPUNIT_ASSERT_EQUAL(B_OK, stream->WriteExactly(data, size));
		CPPUNIT_ASSERT_EQUAL(B_OK, stream->Flush());
		delete stream;
	}

	//! Returns the last Read() result: 0 at the end, or an error.
	ssize_t _DecompressWithInputStream(const void* data, size_t size,
		BMallocIO& decompressed)
	{
		BMemoryIO input(data, size);
		BDataIO* stream;
		CPPUNIT_ASSERT_EQUAL(B_OK,
			fAlgorithm.CreateDecompressingInputStream(&input, NULL, stream));

		char buffer[4096];
		ssize_t bytesRead;
		while ((bytesRead = stream->Read(buffer, sizeof(buffer))) > 0)
			decompressed.Write(buffer, bytesRead);
		delete stream;
		return bytesRead;
	}

	//! The one-shot decoder only accepts complete frames.
	void _CheckFrame(const BMallocIO& compressed, const char* data,
		size_t size)
	{
		iovec input = { (void*)compressed.Buffer(), compressed.BufferLength() };
		char* buffer = (char*)malloc(size + 1);
		iovec output = { buffer, size + 1 };
		status_t status = fAlgorithm.DecompressBuffer(input, output, NULL,
			NULL);
		CPPUNIT_ASSERT_EQUAL(B_OK, status);
		CPPUNIT_ASSERT_EQUAL(size, output.iov_len);
		CPPUNIT_ASSERT(size == 0 || memcmp(buffer, data, size) == 0);
		free(buffer);
	}

private:
	BZstdCompressionAlgorithm	fAlgorithm;
	char*						fData;
};


CPPUNIT_TEST_SUITE_NAMED_REGISTRATION(ZstdCompressionTest,
	getTestSuiteName());
