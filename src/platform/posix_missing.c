// POSIX calls newlib declares and xsdk lacks. The runtime has a use for them only on a PC: listing the graphics cards,
// and stopping the game's threads to start it over. Each fails, and says so once, in case that stops being true.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>

#include "xsdk/log.h"

FILE *popen(const char *command, const char *mode)
{
	(void)command;
	(void)mode;
	errno = ENOSYS;
	return NULL;
}

int pclose(FILE *stream)
{
	(void)stream;
	errno = ENOSYS;
	return -1;
}

int sigaction(int signal_number, const struct sigaction *action, struct sigaction *old_action)
{
	(void)signal_number;
	(void)action;
	(void)old_action;
	errno = ENOSYS;
	return -1;
}

int pthread_kill(pthread_t thread, int signal_number)
{
	(void)thread;
	static bool said;
	if (!said)
		xsdk_log_write("pthread_kill(%d): signals don't exist here; the thread goes on", signal_number);
	said = true;
	return ENOSYS;
}
