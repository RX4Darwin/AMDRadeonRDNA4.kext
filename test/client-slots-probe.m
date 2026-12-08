// How many programs can hold the card at once (the kext's client slots): starts n children, each of which opens a Metal device and keeps
// it until all have started. With a command, runs it while the n are held, so that its client is numbered above them.
//
//   clang -fobjc-arc -O2 test/client-slots-probe.m -framework Foundation -framework Metal -o /tmp/client-slots-probe
//   /tmp/client-slots-probe [n [command ...]]
//
// n is 100 unless given; the system's own programs hold some dozens of slots besides. With 64 slots in all some of the 100 are refused,
// and while the probe holds the rest any other program that starts gets no Metal device either. It runs on the installed driver.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <mach-o/dyld.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

int main(int argc, char **argv)
{
	@autoreleasepool {
		if (argc == 2 && !strcmp(argv[1], "hold")) {   // a child: result on fd 1, held until fd 0 closes
			alarm(300);
			id<MTLDevice> device = MTLCreateSystemDefaultDevice();
			const char got = device ? '1' : '0';
			if (write(1, &got, 1) != 1)
				return 1;
			char end;
			while (read(0, &end, 1) > 0) {}
			return device ? 0 : 1;
		}
		const int n = argc > 1 ? atoi(argv[1]) : 100;
		char self[4096];
		uint32_t size = sizeof(self);
		if (n <= 0 || _NSGetExecutablePath(self, &size))
			return 2;
		int release[2], result[2];
		if (pipe(release) || pipe(result))
			return 2;
		posix_spawn_file_actions_t files;
		posix_spawn_file_actions_init(&files);
		posix_spawn_file_actions_adddup2(&files, release[0], 0);
		posix_spawn_file_actions_adddup2(&files, result[1], 1);
		posix_spawn_file_actions_addclose(&files, release[1]);
		posix_spawn_file_actions_addclose(&files, result[0]);
		int started = 0, held = 0, firstRefused = 0;
		for (int i = 0; i < n; i++) {
			pid_t pid;
			char *args[] = { self, (char *)"hold", NULL };
			if (posix_spawn(&pid, self, &files, NULL, args, environ))
				break;
			started++;
			char got = 0;
			if (read(result[0], &got, 1) != 1)
				break;
			if (got == '1')
				held++;
			else if (!firstRefused)
				firstRefused = i + 1;
		}
		int ran = 0;
		if (argc > 2) {   // (not inheriting the pipes' ends that keep the children waiting)
			fcntl(release[1], F_SETFD, FD_CLOEXEC);
			fflush(stdout);
			pid_t pid;
			int status = 0;
			if (posix_spawnp(&pid, argv[2], NULL, NULL, argv + 2, environ) || waitpid(pid, &status, 0) != pid)
				ran = 127;
			else
				ran = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
			printf("command while held: exit %d\n", ran);
		}
		close(release[1]);
		while (waitpid(-1, NULL, 0) > 0) {}
		printf("%d of %d programs got the card", held, n);
		if (firstRefused)
			printf(" (first refused: number %d)", firstRefused);
		printf("\n");
		return held == n && started == n && !ran ? 0 : 1;
	}
}
