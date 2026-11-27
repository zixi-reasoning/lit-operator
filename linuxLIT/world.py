"""Linux LIT: the Python world.

init is C.  It mounts the system, switch-roots, and then execs this
Python world.  Python owns the console and the LITROOT filesystem; the
LIT engine is the C binary ``/usr/bin/litc`` (interface ``lit_core.h``).

Run LIT computation from here:

    import subprocess
    subprocess.run(["/usr/bin/litc", "--python", "code.bin"])

LIT bytecode:

    subprocess.run(["/usr/bin/litc", "prog.bin"])

Install the system onto a disk from Python:

    install("auto")        # runs /opt/lit/install.py
"""
import code
import sys

sys.path.insert(0, "/opt/lit")


def install(spec="auto"):
    """Python-controlled disk install: /opt/lit/install.py."""
    import install as _install
    return _install.run(spec)


def main():
    banner = (
        "\nLinux LIT — the Python world\n"
        "  init: C; LIT engine: /usr/bin/litc (C, lit_core.h)\n"
        "  install(disk='auto'): Python controls the disk install\n"
        "  subprocess.run(['/usr/bin/litc', '--python', 'code.bin'])\n"
    )
    print(banner, flush=True)
    code.interact(banner="", local={
        "__name__": "__main__",
        "install": install,
    })


if __name__ == "__main__":
    main()
