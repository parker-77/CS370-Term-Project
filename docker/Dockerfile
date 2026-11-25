# Test image for `make linux-test`: gcc plus the headers and tools the supervisor needs.
#   libsystemd-dev  sd_notify() for bouquetd (also needed on the Pi: apt install libsystemd-dev)
#   valgrind        make memcheck
#   python3         make ui-test / ui-crosscheck (the interface, ui/)
# Build once with `make docker-image` (needs network for apt).
FROM gcc:latest
RUN apt-get update \
 && apt-get install -y --no-install-recommends libsystemd-dev valgrind python3 \
 && rm -rf /var/lib/apt/lists/*
