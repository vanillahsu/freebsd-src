/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * asuser user command [argument ...]: used by desktop.sh, as root.
 *
 * Becomes the user, in a session without a terminal, and runs the command in
 * the home directory.  Without the new session, programs of the user could
 * type commands into the terminal of root (TIOCSTI).  The environment is kept,
 * which su(1) would not do for LD_LIBRARY_PATH.  It does not fork.
 */
#include <sys/types.h>
#include <err.h>
#include <login_cap.h>
#include <pwd.h>
#include <unistd.h>

int
main(int argc, char **argv)
{
	struct passwd *pw;

	if (argc < 3)
		errx(1, "usage: asuser user command [argument ...]");
	if ((pw = getpwnam(argv[1])) == NULL)
		errx(1, "no such user: %s", argv[1]);
	if (setsid() == -1)
		err(1, "setsid");
	closefrom(STDERR_FILENO + 1);
	if (setusercontext(NULL, pw, pw->pw_uid, LOGIN_SETALL &
	    ~(LOGIN_SETPATH | LOGIN_SETENV)) != 0)
		err(1, "setusercontext");
	if (pw->pw_uid != 0 && setuid(0) == 0)
		errx(1, "still root");
	if (chdir(pw->pw_dir) != 0 && chdir("/") != 0)
		err(1, "chdir");
	execvp(argv[2], argv + 2);
	err(1, "%s", argv[2]);
}
