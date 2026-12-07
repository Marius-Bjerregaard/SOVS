# Build+flash web UI, building with OVMS's OWN ESP-IDF.
#
# Base: Espressif's IDF 3.3 image (toolchain xtensa-esp32-elf 1.22.0-97, the
# one OVMS's build guide asks for). The stock IDF inside it is replaced by
# OVMS's fork (github.com/openvehicles/esp-idf, v3.3.4 + OVMS patches: heap
# checks, wdt_tasknames, uxMutexesHeld, panic callback, mDNS fixes, ...).
# Building official OVMS against the stock IDF is what forced the source
# patches in the legacy SOVS fork; with this image none are needed.
FROM espressif/idf:release-v3.3

# Pinned commit of openvehicles/esp-idf (master, 2026-11-14). Bump together
# with the ovms submodule when upstream's build guide moves.
ARG OVMS_IDF_REF=b915db05a8fa79ca14ea80871e43f31a2152e3d9

# dos2unix: needed by ovms_webserver/component.mk to build the web UI asset
# bundles (without it they come out EMPTY -> unstyled web UI).
# g++: host unit tests.
RUN apt-get update && apt-get install -y dos2unix g++ && rm -rf /var/lib/apt/lists/*

RUN rm -rf "$IDF_PATH" && \
    git clone https://github.com/openvehicles/esp-idf.git "$IDF_PATH" && \
    cd "$IDF_PATH" && git checkout "$OVMS_IDF_REF" && \
    git submodule update --init --recursive && \
    "$IDF_PATH/tools/idf_tools.py" --non-interactive install required && \
    "$IDF_PATH/tools/idf_tools.py" --non-interactive install-python-env && \
    rm -rf "$IDF_TOOLS_PATH/dist"

# The repo is bind-mounted at /project and owned by the host user.
RUN git config --system --add safe.directory '*'

# server.py + web/ are read live from the bind-mounted repo at /project, so
# editing them only needs a container restart (no image rebuild).
EXPOSE 8000
CMD ["python3", "/project/tools/buildflash/server.py"]
