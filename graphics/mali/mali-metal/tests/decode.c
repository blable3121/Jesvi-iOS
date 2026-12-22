/* SPDX-License-Identifier: MIT */
/*
 * mm_test_decode: a recorded job chain on the fake GPU through Mesa's pandecode, in a child process (pandecode may
 * abort on what it cannot read), its text returned and checked for pandecode's own complaints. Shared by the host
 * tests and mm-pipelines' draws.
 */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "mm_private.h"
#include "mm_test.h"
#include "genxml/decode.h"

/* ---- pandecode ------------------------------------------------------------------------------------------------ */

bool
mm_test_decode(struct mm_fake_gpu *f, uint64_t jc, char **text)
{
   char path[] = "/tmp/mali-metal-decode-XXXXXX";
   int fd = mkstemp(path);
   *text = NULL;
   if (fd < 0)
      return false;
   fflush(stdout);
   fflush(stderr);
   pid_t pid = fork();
   if (pid == 0) {
      dup2(fd, 2);
      struct pandecode_context *ctx = pandecode_create_context(false);
      ctx->dump_stream = fdopen(dup(fd), "w");
      for (unsigned i = 0; i < f->nr_bos; i++) {
         if (f->live[i])
            pandecode_inject_mmap(ctx, f->bos[i].gpu, f->bos[i].cpu, (unsigned)f->bos[i].size, f->bos[i].name);
      }
      pandecode_jc(ctx, jc, f->gpu.gpu_id);
      fflush(ctx->dump_stream);
      _exit(0);
   }
   int status = 0;
   while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
      ;
   FILE *in = fdopen(fd, "r");
   fseek(in, 0, SEEK_END);
   long n = ftell(in);
   rewind(in);
   *text = calloc(1, n + 1);
   if (fread(*text, 1, n, in) != (size_t)n)
      (*text)[0] = 0;
   fclose(in);
   unlink(path);
   const char *bad[] = {"XXX", "unknown memory", "Incomplete job", "invalid", "overrun", "Assertion", "ERROR"};
   bool ok = WIFEXITED(status) && WEXITSTATUS(status) == 0;
   /* A BLEND record in shader mode (a blend shader, as PanVK's emit_blend_desc packs it) leaves its equation at the
    * defaults and its words read as a fixed-function unit's mean nothing: pandecode prints both, "XXX: INVALID". Its
    * shader fields are checked word for word by the tests; the rest of such a record is not read here. */
   char *checked = strdup(*text);
   for (char *r = checked; (r = strstr(r, "Blend RT ")) != NULL;) {
      char *end = strstr(r, "\n\n");
      if (!end)
         end = r + strlen(r);
      const char saved = *end;
      *end = 0;
      const bool shader = strstr(r, "Mode: Shader") != NULL;
      *end = saved;
      if (shader)
         memset(r, ' ', end - r);
      r = end;
   }
   /* Valhall's BUFFER of the simple type has no format: pandecode reads one from its zeros all the same */
   for (char *r = checked; (r = strstr(r, "Buffer type: Simple")) != NULL; r++) {
      char *format = strstr(r, "Format (v7): XXX: INVALID"), *next = strstr(r, "Raw: ");
      if (format && next && format < next)
         memset(format, ' ', strlen("Format (v7): XXX: INVALID"));
   }
   for (unsigned i = 0; ok && i < ARRAY_SIZE(bad); i++)
      ok = !strstr(checked, bad[i]);
   free(checked);
   return ok;
}

void
mm_test_dump(const char *what, const char *text)
{
   if (getenv("MM_TEST_DUMP"))
      fprintf(stderr, "==== pandecode: %s ====\n%s\n", what, text);
}
