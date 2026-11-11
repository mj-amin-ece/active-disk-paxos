# The environment of the GitHub workflow (.github/workflows/check.yml), for `just check-ubuntu`. It is the runner's
# Ubuntu release with the packages the workflow's "Dependencies" step installs and a user that is not root. uv and
# pre-commit come through pipx. A test keeps the two package lists the same
# (analysis/docs/test_workflow_container.py).
FROM ubuntu:24.04
ENV DEBIAN_FRONTEND=noninteractive
# The first three are in the runner's image already.
RUN apt-get update && apt-get install -y sudo git ca-certificates \
    g++-13 cmake ninja-build libfmt-dev libbpf-dev libxdp-dev libibverbs-dev libcgroup-dev pkg-config clang \
    gcc-multilib python3-clang python3-pytest clang-tidy clang-format mold just python3-pip pipx \
    && rm -rf /var/lib/apt/lists/*
RUN echo "ubuntu ALL=(ALL) NOPASSWD:ALL" > /etc/sudoers.d/ubuntu
# The tests that need root skip without it, as on the runner.
USER ubuntu
ENV PATH=/home/ubuntu/.local/bin:$PATH
# The interpreters uv downloads go under the cache, which `just check-ubuntu` keeps in a volume: the environment of
# the CloudLab tooling then finds its interpreter again at the next run.
ENV UV_PYTHON_INSTALL_DIR=/home/ubuntu/.cache/uv-python
RUN pipx install uv && pipx install pre-commit && mkdir -p /home/ubuntu/work /home/ubuntu/.cache
WORKDIR /home/ubuntu/work
