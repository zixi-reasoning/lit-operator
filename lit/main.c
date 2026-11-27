/*
 * lit/main.c — the C dispatcher.  No CPython, no libpython, no VM.
 *
 * LIT's interface is C: lit_core.h / lit_core.c.  This binary is only
 * the dispatcher:
 *
 *     lit bytecode prog.bin          # LIT bytecode -> the C engine
 *     lit bytecode --python code.bin # Python 16-bit code units -> the C engine
 *     litc prog.bin                  # the C-only engine itself
 *
 * There is no Python launcher, no CPython, and no Python glue in this
 * path.  `litc --python` turns a raw Python code-unit stream into LIT
 * variables and runs the VF machine; Python itself is not needed.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int exec_tool(const char *tool, int argc, char **argv, int start)
{
    char **cargv;
    int n = 0;

    cargv = malloc((size_t)(argc - start + 2) * sizeof(char *));
    if (!cargv) {
        fprintf(stderr, "lit: out of memory\n");
        return 1;
    }
    cargv[n++] = (char *)tool;
    for (int i = start; i < argc; i++) {
        cargv[n++] = argv[i];
    }
    cargv[n] = NULL;
    execvp(tool, cargv);
    fprintf(stderr, "lit: cannot exec %s: %s\n", tool, strerror(errno));
    free(cargv);
    return 127;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "bytecode") == 0) {
        /* The C-only LIT bytecode engine. */
        return exec_tool("litc", argc, argv, 2);
    }
    fprintf(stderr,
            "usage: lit bytecode [-n slots] [-k clusters] [-L bits] [file]\n"
            "       lit bytecode --python [-k lanes] [-t ticks] codeunits.bin\n"
            "       litc [-n slots] [-k clusters] [-L bits] [file]\n"
            "       litc --python [-k lanes] [-t ticks] codeunits.bin\n"
            "\n"
            "lit is the C dispatcher; litc is the C-only LIT bytecode\n"
            "engine.  --python feeds raw Python 16-bit code units into the\n"
            "same VF machine; no CPython is involved.\n");
    return 2;
}
