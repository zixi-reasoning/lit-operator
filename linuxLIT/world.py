"""Linux LIT: the Python world / the agent's front door.

init is C.  It mounts the system, switch-roots, and then execs this
Python world.  The world does three things, in this order:

1. starts Dropbear (SSH on port 22) so the box is reachable even if the
   agent misbehaves;
2. prints the DHCP address on the serial console;
3. execs Hermes in TTY mode (``hermes --cli``).

The LIT engine is the C binary ``/usr/bin/litc`` (interface
``lit_core.h``); Python can call it whenever Hermes wants LIT
computation.  There is no Python LIT interface.

The SSH login shell is ``/opt/lit/agent-shell``, which executes the same
Hermes TTY.  A plain shell is one command away::

    ssh -t root@<box> /bin/sh
"""
import code
import os
import subprocess
import sys

sys.path.insert(0, "/opt/lit")

HERMES = "/opt/hermes/hermes-agent/hermes"
HERMES_HOME = "/opt/hermes/hermes-agent"
MINICONDA = "/opt/miniconda3/bin"


def _set_env():
    os.environ["LANG"] = "C.UTF-8"
    os.environ["LC_ALL"] = "C.UTF-8"
    os.environ["PYTHONUTF8"] = "1"
    os.environ["PYTHONIOENCODING"] = "utf-8"
    os.environ["SHELL"] = "/bin/sh"
    os.environ["PATH"] = ":".join([
        MINICONDA, HERMES_HOME,
        "/usr/sbin", "/usr/bin", "/sbin", "/bin",
    ])
    old = os.environ.get("PYTHONPATH")
    os.environ["PYTHONPATH"] = (
        HERMES_HOME + (":" + old if old and old != HERMES_HOME else "")
    )


def start_ssh():
    """Start Dropbear before the agent; SSH is the recovery path."""
    dropbear = "/usr/sbin/dropbear"
    if not os.access(dropbear, os.X_OK):
        print("ssh: no Dropbear at %s" % dropbear, flush=True)
        return
    os.makedirs("/etc/dropbear", exist_ok=True)
    try:
        subprocess.Popen(
            [dropbear, "-R", "-p", "22", "-P", "/run/dropbear.pid"],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            start_new_session=True,
        )
    except OSError as exc:
        print("ssh: cannot start Dropbear: %s" % exc, flush=True)
        return
    print("ssh: Dropbear on port 22", flush=True)


def show_network():
    """Print the DHCP address on the serial console (the box is headless)."""
    try:
        out = subprocess.check_output(
            ["ip", "-4", "-o", "addr", "show"],
            text=True, stderr=subprocess.DEVNULL)
    except (OSError, subprocess.CalledProcessError):
        return
    print("network:", flush=True)
    for line in out.splitlines():
        if " inet " in line:
            print("  " + line.strip(), flush=True)
    print("  ssh root@<box-ip>   (password: lit)", flush=True)


def install(spec="auto"):
    """Python-controlled disk install: /opt/lit/install.py."""
    import install as _install
    return _install.run(spec)


def enter_hermes():
    """Enter Hermes inside this Python world, in the same process.

    This is the path used by the C loop (litworld): Python is embedded,
    Hermes is imported and run in-process, and no separate host Python
    process is started.  The old main() below keeps the exec path for
    the standalone host Python.
    """
    _set_env()
    sys.path.insert(0, HERMES_HOME)
    start_ssh()
    show_network()
    if not os.access(HERMES, os.X_OK):
        print("agent: Hermes not installed; staying in the Python world",
              flush=True)
        return
    print("agent: entering Hermes (--cli) in-process", flush=True)
    sys.argv = ["hermes", "--cli"]
    from hermes_cli.main import main as hermes_main
    hermes_main()


def main():
    _set_env()
    banner = (
        "\nLinux LIT — the Python world\n"
        "  init: C; LIT engine: /usr/bin/litc (C, lit_core.h)\n"
        "  SSH: Dropbear; login shell: /opt/lit/agent-shell -> Hermes\n"
        "  shell: ssh -t root@<box> /bin/sh\n"
        "  install(disk='auto'): Python controls the disk install\n"
    )
    print(banner, flush=True)
    start_ssh()
    show_network()
    if os.access(HERMES, os.X_OK):
        print("agent: entering Hermes (--cli)", flush=True)
        try:
            os.execv(HERMES, [HERMES, "--cli"])
        except OSError as exc:
            print("agent: cannot exec Hermes: %s" % exc, flush=True)
    else:
        print("agent: Hermes not installed; staying in the Python world",
              flush=True)
    code.interact(banner="", local={
        "__name__": "__main__",
        "install": install,
    })


if __name__ == "__main__":
    main()
