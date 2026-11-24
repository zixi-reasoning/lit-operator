import sys

from setuptools import Extension, setup

compile_args = ["-O3", "-std=c11"]
link_args = []

if sys.platform.startswith("linux"):
    # The cluster loop is the broadcast parallel loop.  Without OpenMP the
    # extension still builds; the pragma is simply ignored.
    compile_args.append("-fopenmp")
    link_args.append("-fopenmp")

setup(
    name="lit",
    version="0.1.0",
    description="LIT Machine: broadcast + VF graph + strict-less Hamming",
    packages=["lit"],
    entry_points={"console_scripts": ["lit=lit.cli:main"]},
    ext_modules=[
        Extension(
            "lit._lit",
            sources=["lit/_lit.c"],
            extra_compile_args=compile_args,
            extra_link_args=link_args,
        )
    ],
    python_requires=">=3.9",
)
