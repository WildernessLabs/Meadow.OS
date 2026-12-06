#
#   Image for the clang-tidy workflow (.github/workflows/clang-tidy.yml).
#
#   Built on the OS build image (DockerFiles/Build/Dockerfile), which the workflow builds first
#   and tags nuttx-build, so the compile commands come from the same toolchain as the build.
#   This adds:
#
#     - bear, which records the compile commands of a build (scripts/clion_compile_commands.sh);
#     - clang-tidy from apt.llvm.org.  Ubuntu 22.04's own packages stop at clang-tidy 15, which
#       lacks several of the checks in .clang-tidy.
#
#   Keep CLANG_TIDY_VERSION at a release that reports nothing on main.  LLVM 22 reports
#   readability-implicit-bool-conversion for C logical expressions (an int in C) returned
#   as bool, which LLVM 23 does not.
#
ARG BASE_IMAGE=nuttx-build
#
#   The same platform as the build image, so the locally built tag is found rather than pulled.
#
FROM --platform=linux/amd64 ${BASE_IMAGE}

ARG CLANG_TIDY_VERSION=23

USER root
RUN set -eux; \
        apt-get update; \
        apt-get install -y --no-install-recommends bear ca-certificates gnupg wget; \
        wget -qO- https://apt.llvm.org/llvm-snapshot.gpg.key | gpg --dearmor -o /usr/share/keyrings/llvm.gpg; \
        echo "deb [signed-by=/usr/share/keyrings/llvm.gpg] http://apt.llvm.org/jammy/ llvm-toolchain-jammy-${CLANG_TIDY_VERSION} main" \
            > /etc/apt/sources.list.d/llvm.list; \
        apt-get update; \
        apt-get install -y --no-install-recommends clang-tidy-${CLANG_TIDY_VERSION}; \
        rm -rf /var/lib/apt/lists/*; \
        clang-tidy-${CLANG_TIDY_VERSION} --version

#
#   clang-tidy.sh takes clang-tidy from CLANG_TIDY first.
#
ENV CLANG_TIDY=/usr/bin/clang-tidy-${CLANG_TIDY_VERSION}

USER dev
