FROM archlinux:latest

# Release
RUN pacman -Syu --noconfirm \
    && pacman -S --noconfirm \
    boost \
    botan \
    chrono-date \
    cmake \
    docopt \
    emscripten \
    fmt \
    gcc \
    imagemagick \
    make \
    microsoft-gsl \
    nginx \
    ninja \
    onetbb \
    openssl \
    perl \
    protobuf \
    range-v3 \
    spdlog \
    sqlite \
    sudo \
    util-linux \
    && pacman -Scc --noconfirm \
    && ln -sf /usr/share/zoneinfo/Europe/Berlin /etc/localtime

# Debug/Develop
RUN pacman -S --noconfirm \
    catch2 \
    ccache \
    clang \
    debugedit \
    fakeroot \
    gdb \
    git \
    less \
    openssh \
    pkgfile \
    python \
    python-fonttools \
    python-protobuf \
    python-pytest \
    python-pytest-asyncio \
    python-pytest-timeout \
    python-websockets \
    vim \
    && pacman -Scc --noconfirm \
    && pkgfile --update

RUN cd /tmp \
    && mkdir stdexec \
    && cd stdexec \
    && git init -b main \
    && git remote add origin https://github.com/NVIDIA/stdexec.git \
    && git fetch --depth 1 origin 394a7c50237fbe3151350027a7786f001de67355 \
    && git checkout FETCH_HEAD \
    && cmake -H. -Bbuild -GNinja -DCMAKE_BUILD_TYPE=Release -DSTDEXEC_BUILD_TESTS=OFF -DSTDEXEC_BUILD_EXAMPLES=OFF -DSTDEXEC_ENABLE_ASIO=ON -DSTDEXEC_ENABLE_TBB=ON \
    && cmake --build build --parallel \
    && cmake --install build \
    && cd - \
    && rm -rf stdexec

RUN useradd -m -G wheel archuser \
    && echo 'archuser ALL=(ALL) NOPASSWD:ALL' >> /etc/sudoers

USER archuser

# The packages of the AUR are installed with yay, which doesn't run as root
RUN cd /tmp \
    && git clone --depth=1 https://aur.archlinux.org/yay-bin.git \
    && cd yay-bin \
    && makepkg -si --noconfirm \
    && cd - \
    && rm -rf yay-bin \
    && yay -S --noconfirm cmake-format sqlitecpp \
    && yay -Scc --noconfirm

CMD ["/bin/bash"]
