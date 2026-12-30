/*
 * Copyright 2004-2010, Jérôme Duval. All rights reserved.
 * Distributed under the terms of the MIT License.
 * Original code from ZipOMatic by jonas.sundstrom@kirilla.com
 */
#include "ExpanderThread.h"


#include <errno.h>
#include <image.h>
#include <poll.h>
#include <signal.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#include <Messenger.h>
#include <Path.h>


const char* ExpanderThreadName = "ExpanderThread";


ExpanderThread::ExpanderThread(BMessage* refs_message, BMessenger* messenger)
	:
	GenericThread(ExpanderThreadName, B_NORMAL_PRIORITY, refs_message),
	fWindowMessenger(messenger),
	fThreadId(-1),
	fStdIn(-1),
	fStdOut(-1),
	fStdErr(-1),
	fExpanderOutput(NULL),
	fExpanderError(NULL)
{
	SetDataStore(new BMessage(*refs_message));
		// leak?
	// prevents bug with B_SIMPLE_DATA
	// (drag&drop messages)
}


ExpanderThread::~ExpanderThread()
{
	delete fWindowMessenger;
}


status_t
ExpanderThread::ThreadStartup()
{
	status_t status = B_OK;
	entry_ref srcRef;
	entry_ref destRef;
	BString cmd;

	if ((status = GetDataStore()->FindString("cmd", &cmd)) != B_OK)
		return status;

	if ((status = GetDataStore()->FindRef("srcRef", &srcRef)) != B_OK)
		return status;

	if (GetDataStore()->FindRef("destRef", &destRef) == B_OK) {
		BPath path(&destRef);
		chdir(path.Path());
	}

	ReplacePlaceHolders(cmd, srcRef, destRef);

	int32 argc = 3;
	const char** argv = new const char * [argc + 1];

	argv[0] = strdup("/bin/sh");
	argv[1] = strdup("-c");
	argv[2] = strdup(cmd.String());
	argv[argc] = NULL;

	fThreadId = PipeCommand(argc, argv, fStdIn, fStdOut, fStdErr);

	delete [] argv;

	if (fThreadId < 0)
		return fThreadId;

	// lower the command priority since it is a background task.
	set_thread_priority(fThreadId, B_LOW_PRIORITY);

	resume_thread(fThreadId);

	int flags = fcntl(fStdOut, F_GETFL, 0);
	flags |= O_NONBLOCK;
	fcntl(fStdOut, F_SETFL, flags);
	flags = fcntl(fStdErr, F_GETFL, 0);
	flags |= O_NONBLOCK;
	fcntl(fStdErr, F_SETFL, flags);

	fExpanderOutput = fdopen(fStdOut, "r");
	fExpanderError = fdopen(fStdErr, "r");

	return B_OK;
}


status_t
ExpanderThread::ExecuteUnit(void)
{
	// read output and error from command
	// send it to window

	// Read everything there is, in messages of up to 50 lines, and only
	// wait when there was nothing: reading 50 lines every 100 ms made
	// large archives take several times longer than the command itself.
	bool readSomething = false;
	BMessage message('outp');
	int32 lines = 0;
	while (fgets(fExpanderOutputBuffer, LINE_MAX, fExpanderOutput) != NULL) {
		message.AddString("output", fExpanderOutputBuffer);
		readSomething = true;
		if (++lines == 50) {
			_SendOutput(message);
			message.MakeEmpty();
			lines = 0;
		}
	}
	if (lines > 0)
		_SendOutput(message);

	if (feof(fExpanderOutput))
		return EOF;

	// one error line at a time: each one can stop the command for an alert
	if (fgets(fExpanderOutputBuffer, LINE_MAX, fExpanderError) != NULL) {
		readSomething = true;
		if (strcmp(fExpanderOutputBuffer, "\n") != 0) {
			BMessage error('errp');
			error.AddString("error", fExpanderOutputBuffer);
			fWindowMessenger->SendMessage(&error);
		}
	}

	// The streams are non-blocking. When there was nothing to read, wait
	// until the command writes to either pipe; the timeout lets
	// GenericThread see a quit request. When something was read, return
	// without waiting: more error lines may be in the stream's buffer,
	// where poll() does not see them.
	if (!readSomething) {
		struct pollfd fds[2];
		fds[0].fd = fStdOut;
		fds[0].events = POLLIN;
		// a closed error pipe would make poll() return at once
		fds[1].fd = feof(fExpanderError) ? -1 : fStdErr;
		fds[1].events = POLLIN;
		poll(fds, 2, 100);
	}

	return B_OK;
}


void
ExpanderThread::_SendOutput(BMessage& message)
{
	// Wait until the window has taken the lines, for at most a second: the
	// window then sets the pace. Otherwise the output of a long listing
	// piles up in its queue faster than it can insert it, and the window is
	// slow to answer until it has caught up. The limit keeps a window that
	// is busy elsewhere, or that waits for the command itself to stop, from
	// holding up this thread.
	BMessage reply;
	fWindowMessenger->SendMessage(&message, &reply, B_INFINITE_TIMEOUT,
		1000000);
}


void
ExpanderThread::PushInput(BString text)
{
	text += "\n";
	write(fStdIn, text.String(), text.Length());
}


status_t
ExpanderThread::ThreadShutdown(void)
{
	close(fStdIn);
	close(fStdOut);
	close(fStdErr);

	return B_OK;
}


void
ExpanderThread::ThreadStartupFailed(status_t status)
{
	fprintf(stderr, "ExpanderThread::ThreadStartupFailed() : %s\n",
		strerror(status));

	Quit();
}


void
ExpanderThread::ExecuteUnitFailed(status_t status)
{
	if (status == EOF) {
		// thread has finished, been quit or killed, we don't know
		fWindowMessenger->SendMessage(new BMessage('exit'));
	} else {
		// explicit error - communicate error to Window
		fWindowMessenger->SendMessage(new BMessage('exrr'));
	}

	Quit();
}


void
ExpanderThread::ThreadShutdownFailed(status_t status)
{
	fprintf(stderr, "ExpanderThread::ThreadShutdownFailed() %s\n",
		strerror(status));
}


status_t
ExpanderThread::ProcessRefs(BMessage *msg)
{
	return B_OK;
}


thread_id
ExpanderThread::PipeCommand(int argc, const char** argv, int& in, int& out,
	int& err, const char** envp)
{
	// This function written by Peter Folk <pfolk@uni.uiuc.edu>
	// and published in the BeDevTalk FAQ
	// http://www.abisoft.com/faq/BeDevTalk_FAQ.html#FAQ-209

	// Save current FDs
	int old_out = dup(1);
	int old_err = dup(2);

	int filedes[2];

	// create new pipe FDs as stdout, stderr
	pipe(filedes);  dup2(filedes[1], 1); close(filedes[1]);
	out = filedes[0]; // Read from out, taken from cmd's stdout
	pipe(filedes);  dup2(filedes[1], 2); close(filedes[1]);
	err = filedes[0]; // Read from err, taken from cmd's stderr

	// taken from pty.cpp
	// create a tty for stdin, as utilities don't generally use stdin
	int master = posix_openpt(O_RDWR);
	if (master < 0)
		return -1;

	int slave;
	const char* ttyName;
	if (grantpt(master) != 0 || unlockpt(master) != 0
		|| (ttyName = ptsname(master)) == NULL
		|| (slave = open(ttyName, O_RDWR | O_NOCTTY)) < 0) {
		close(master);
		return -1;
	}

	int pid = fork();
	if (pid < 0) {
		close(master);
		close(slave);
		return -1;
	}

	// child
	if (pid == 0) {
		close(master);

		setsid();
		if (ioctl(slave, TIOCSCTTY, NULL) != 0) {
			close(slave);
			return -1;
		}

		dup2(slave, 0);
		close(slave);

		// "load" command.
		execv(argv[0], (char *const *)argv);

		// shouldn't get here
		_exit(-1);
	}

	// parent
	close (slave);
	in = master;

	// Restore old FDs
	close(1); dup(old_out); close(old_out);
	close(2); dup(old_err); close(old_err);

	// Theoretically I should do loads of error checking, but
	// the calls aren't very likely to fail, and that would
	// muddy up the example quite a bit. YMMV.

	return pid;
}


status_t
ExpanderThread::SuspendExternalExpander()
{
	thread_info info;
	status_t status = get_thread_info(fThreadId, &info);

	if (status == B_OK)
		return send_signal(-fThreadId, SIGSTOP);
	else
		return status;
}


status_t
ExpanderThread::ResumeExternalExpander()
{
	thread_info info;
	status_t status = get_thread_info(fThreadId, &info);

	if (status == B_OK)
		return send_signal(-fThreadId, SIGCONT);
	else
		return status;
}


status_t
ExpanderThread::InterruptExternalExpander()
{
	thread_info info;
	status_t status = get_thread_info(fThreadId, &info);

	if (status == B_OK) {
		status = send_signal(-fThreadId, SIGINT);
		WaitOnExternalExpander();
	}

	return status;
}


status_t
ExpanderThread::WaitOnExternalExpander()
{
	thread_info info;
	status_t status = get_thread_info(fThreadId, &info);

	if (status == B_OK)
		return wait_for_thread(fThreadId, &status);
	else
		return status;
}


// #pragma mark -


static BString
quoted_for_shell(const char* value)
{
	BString result(value);
	result.CharacterEscape("\\\"$`", '\\');
	result.Prepend("\"");
	result.Append("\"");
	return result;
}


/* static */ void
ExpanderThread::ReplacePlaceHolders(BString& cmd, const entry_ref& srcRef,
	const entry_ref& destRef)
{
	static const char* const kPlaceHolders[] = {
		"input_file",			// full path to input file
		"input_dir",			// full path of input file's parent dir
		"input_basename",		// with extension
		"input_basename_noext",	// without extension
		"output_dir",			// full path to destination dir
		"output_file"			// = output_dir/input_basename_noext
	};
	// each %placeHolder% has the following variant:
	// - %placeHolder|noquote%, for a value NOT in double quote
	// and the good old %s stands for the quoted input file.
	static const char kNoQuote[] = "|noquote%";

	BPath inputFile(&srcRef);
	BPath inputDir;
	inputFile.GetParent(&inputDir);
	BPath outputDir(&destRef);

	// Only the file name loses its extension, never a dot in the folder.
	BString basenameNoExtension(inputFile.Leaf());
	int32 extensionPos = basenameNoExtension.FindLast('.');
	if (extensionPos != B_ERROR) {
		basenameNoExtension.Remove(extensionPos,
			basenameNoExtension.Length() - extensionPos);
	}

	BString values[B_COUNT_OF(kPlaceHolders)];
	values[0] = inputFile.Path();
	values[1] = inputDir.Path();
	values[2] = inputFile.Leaf();
	values[3] = basenameNoExtension;
	values[4] = outputDir.Path();
	values[5].SetToFormat("%s/%s", outputDir.Path(),
		basenameNoExtension.String());

	// Substitute in a single pass over the rule's command, so that a value
	// that has been put in is never scanned for placeholders again: file
	// names can contain "%s" or "%output_dir%", and replacing those inside
	// an already quoted value would end the quoting.
	const BString pattern(cmd);
	const char* text = pattern.String();
	cmd.Truncate(0);
	while (*text != '\0') {
		if (*text != '%') {
			cmd.Append(*text, 1);
			text++;
			continue;
		}

		int32 length = 0;
		const char* value = NULL;
		bool quote = true;
		for (uint32 i = 0; i < B_COUNT_OF(kPlaceHolders); i++) {
			size_t nameLength = strlen(kPlaceHolders[i]);
			if (strncmp(text + 1, kPlaceHolders[i], nameLength) != 0)
				continue;
			const char* end = text + 1 + nameLength;
			if (*end == '%')
				length = nameLength + 2;
			else if (strncmp(end, kNoQuote, sizeof(kNoQuote) - 1) == 0) {
				length = 1 + nameLength + sizeof(kNoQuote) - 1;
				quote = false;
			} else
				continue;
			value = values[i].String();
			break;
		}
		if (value == NULL && text[1] == 's') {
			length = 2;
			value = values[0].String();
		}

		if (value == NULL) {
			cmd.Append('%', 1);
			text++;
			continue;
		}

		if (quote)
			cmd << quoted_for_shell(value);
		else
			cmd << value;
		text += length;
	}
}
