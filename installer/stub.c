// Main program of the game apps the installer makes: runs the app's Contents/Resources/run script and
// waits, so permissions macOS grants the app (Accessibility, for Detroit's OK box) cover the script.
#include <libgen.h>
#include <mach-o/dyld.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
extern char **environ;

int main(void) {
  char exe[2048], script[2200];
  uint32_t n = sizeof exe;
  if (_NSGetExecutablePath(exe, &n)) return 1;
  snprintf(script, sizeof script, "%s/../Resources/run", dirname(exe));
  char *argv[] = {"/bin/zsh", script, NULL};
  setenv("DOOMVK_APP", "1", 1);
  pid_t pid;
  if (posix_spawn(&pid, "/bin/zsh", NULL, NULL, argv, environ)) return 1;
  int st;
  waitpid(pid, &st, 0);
  return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
