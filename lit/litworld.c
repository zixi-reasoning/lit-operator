/*
 * litworld — the LIT C loop that hosts the Python world.
 *
 * The boot chain is C init -> this C loop -> Python -> Hermes.  Python
 * is embedded with libpython; no separate host Python process is
 * started, and Hermes runs inside this process.  The C loop owns the
 * clock and is the ABI boundary: everything the world needs (pty,
 * network, filesystem view) is meant to be provided here or by LIT
 * operators, not by a host interpreter process.
 */
#include <Python.h>

#include <stdio.h>

static const char *WORLD =
    "import sys\n"
    "sys.path.insert(0, '/opt/lit')\n"
    "sys.path.insert(0, '/opt/hermes/hermes-agent')\n"
    "import world\n"
    "world.enter_hermes()\n";

int main(int argc, char **argv)
{
    PyStatus status;
    PyConfig config;
    int rc;

    (void)argc;
    (void)argv;

    PyConfig_InitPythonConfig(&config);
    /* Keep our own argv out of the embedded interpreter. */
    config.parse_argv = 0;
    PyConfig_SetBytesString(&config, &config.program_name,
                            "/usr/bin/litworld");
    /* Miniconda is the Python runtime; the C loop embeds it. */
    PyConfig_SetBytesString(&config, &config.home, "/opt/miniconda3");
    PyConfig_SetBytesString(&config, &config.prefix, "/opt/miniconda3");
    PyConfig_SetBytesString(&config, &config.exec_prefix, "/opt/miniconda3");

    status = Py_InitializeFromConfig(&config);
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status)) {
        Py_ExitStatusException(status);
    }

    rc = PyRun_SimpleString(WORLD);
    if (Py_FinalizeEx() < 0) {
        return 1;
    }
    return rc == 0 ? 0 : 1;
}
