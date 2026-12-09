# AIML — reproducible build from the pinned dependency set.
#
# NOT YET VERIFIED: no container runtime was available on the development
# machine, so this file is the host build of BUILDING.md transcribed, not a
# recipe that has been run. Expect to adjust it on first use.
#
#   docker build -t aiml:dev .
#   docker run --rm aiml:dev out/aiml/aiml tests/test.aiml
#
# The image builds the compiler and the runtime. Tests that need a display,
# audio device, network peer or GPU do not run in a plain container.

FROM ubuntu:24.04

# Ubuntu 24.04 is the host the dependency pins in exodus.json were taken from.
# Only what the build itself needs: `aiml build` fetches every pinned .deb into
# __exodus_cache/ and unpacks it there, without root (BUILDING.md section 3).
ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        ca-certificates \
        curl \
        g++ \
        git \
    && rm -rf /var/lib/apt/lists/*

# The seed: a released aiml builds this tree (spec/68, phase 2). Releases from
# v2.0.0.11 on can (#48). Checked against the release's .sha256.
ARG AIML_SEED=v2.0.0.13
RUN set -e; P="aiml-${AIML_SEED}-linux-x86_64"; cd /tmp; \
    curl -fsSLO "https://github.com/Pymann/aiml/releases/download/${AIML_SEED}/${P}.tar.gz"; \
    curl -fsSLO "https://github.com/Pymann/aiml/releases/download/${AIML_SEED}/${P}.tar.gz.sha256"; \
    sha256sum -c "${P}.tar.gz.sha256"; tar -xzf "${P}.tar.gz"; \
    "${P}/bin/aiml" venv /opt/aiml-seed; cp --update=none "${P}"/lib/*.so* /opt/aiml-seed/lib/; \
    rm -rf "/tmp/${P}" /tmp/*.tar.gz*

WORKDIR /work
COPY . /work

# apt-get download needs current package lists; the pins are exact versions, so
# a stale list makes the download fail rather than silently pick another build.
# Compiler first, then the runtime it links against. The wasm config is left
# out: it builds emsdk from git (large).
RUN apt-get update \
    && /opt/aiml-seed/bin/aiml build -c exodus.json -j "$(nproc)" \
    && /opt/aiml-seed/bin/aiml build -c exodus2.json -j "$(nproc)" \
    && rm -rf /var/lib/apt/lists/*

RUN out/aiml/aiml tests/test.aiml; \
    test $? -eq 42   # tests/test.aiml ends in sys.exit(42)

CMD ["bash"]
