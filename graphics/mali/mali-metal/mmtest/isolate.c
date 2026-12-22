/* SPDX-License-Identifier: MIT */
/* mm_isolate: see isolate.h */
#include "isolate.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define ISOLATE_KEEP 4096       /* the child's output the parent keeps: the first 4 KB (an assertion comes first) */
#define ISOLATE_MARK "\001why:"   /* WORK's reason, after the child's own output */
#define ISOLATE_MADE 0
#define ISOLATE_NOT  10           /* not 1: a sanitizer's or a runtime's own exit is a death, not a refusal */

const char *
mm_isolate_death_line(const char *text, size_t *len)
{
   static const char *const marks[] = { "Assertion failed", "UNREACHABLE", "Unreachable", NULL };
   for (const char *line = text; line && *line; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : NULL) {
      const size_t n = strcspn(line, "\n");
      for (unsigned i = 0; marks[i]; i++) {
         const char *m = strstr(line, marks[i]);
         if (m && m < line + n) {
            *len = n;
            return line;
         }
      }
   }
   *len = 0;
   return NULL;
}

static void
child(mm_isolate_work work, void *arg, unsigned seconds, int fd, char *why, size_t size)
{
   dup2(fd, STDERR_FILENO);
   if (seconds)
      alarm(seconds);
   why[0] = '\0';
   const int r = work(arg, why, size);
   if (r == 1) {
      const size_t n = strnlen(why, size);
      (void)!write(fd, ISOLATE_MARK, sizeof(ISOLATE_MARK) - 1);
      (void)!write(fd, why, n);
   }
   _exit(r == 0 ? ISOLATE_MADE : r == 1 ? ISOLATE_NOT : 3);
}

enum mm_isolate_result
mm_isolate(mm_isolate_work work, void *arg, unsigned seconds, char *why, size_t size)
{
   char text[ISOLATE_KEEP + 1];
   size_t have = 0;
   int fds[2], status = 0;

   if (size)
      why[0] = '\0';
   if (pipe(fds)) {
      snprintf(why, size, "isolate: pipe: %s", strerror(errno));
      return MM_ISOLATE_ERROR;
   }
   fflush(stdout);
   fflush(stderr);
   const pid_t pid = fork();
   if (pid < 0) {
      snprintf(why, size, "isolate: fork: %s", strerror(errno));
      close(fds[0]);
      close(fds[1]);
      return MM_ISOLATE_ERROR;
   }
   if (pid == 0) {
      close(fds[0]);
      child(work, arg, seconds, fds[1], why, size);
   }
   close(fds[1]);
   for (;;) {
      char chunk[512];
      const ssize_t n = read(fds[0], chunk, sizeof(chunk));
      if (n < 0 && errno == EINTR)
         continue;
      if (n <= 0)
         break;
      const size_t take = (size_t)n < ISOLATE_KEEP - have ? (size_t)n : ISOLATE_KEEP - have;
      memcpy(text + have, chunk, take);
      have += take;
   }
   close(fds[0]);
   text[have] = '\0';
   while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
      ;
   if (WIFEXITED(status) && WEXITSTATUS(status) == ISOLATE_MADE)
      return MM_ISOLATE_MADE;
   if (WIFEXITED(status) && WEXITSTATUS(status) == ISOLATE_NOT) {
      const char *mark = strstr(text, ISOLATE_MARK);
      snprintf(why, size, "%s", mark ? mark + sizeof(ISOLATE_MARK) - 1 : "(no reason)");
      return MM_ISOLATE_NOT;
   }
   size_t len;
   const char *line = mm_isolate_death_line(text, &len);
   if (line)
      snprintf(why, size, "the compiler died: %.*s", (int)len, line);
   else if (WIFSIGNALED(status))
      snprintf(why, size, "the compiler died: signal %d%s", WTERMSIG(status),
               WTERMSIG(status) == SIGALRM ? " (out of time)" : "");
   else
      snprintf(why, size, "the compiler died: exit %d", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
   return MM_ISOLATE_DIED;
}
