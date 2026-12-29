#!/usr/bin/env bash
# Builds the PS5 Payload SDK (FW 14.42+ support via ps5-payload-dev/sdk master)
# plus static cross-compiled mbedTLS, zlib, bzip2, xz (liblzma), zstd, libarchive,
# and libcurl with DNS-over-HTTPS (for nanoDNS compatibility).
#
# Usage:
#   PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk bash .github/scripts/setup-sdk.sh
#
# Host requirements: git, clang-18, lld-18, llvm-18, make, wget, tar, xz-utils, python3, python3-pyelftools.
set -euo pipefail

SDK_REF="${SDK_REF:-master}"
MBEDTLS_VERSION="${MBEDTLS_VERSION:-3.6.0}"
ZLIB_VERSION="${ZLIB_VERSION:-1.3.1}"
BZIP2_VERSION="${BZIP2_VERSION:-1.0.8}"
XZ_VERSION="${XZ_VERSION:-5.6.4}"
ZSTD_VERSION="${ZSTD_VERSION:-1.5.7}"
LIBARCHIVE_VERSION="${LIBARCHIVE_VERSION:-3.8.12}"
CURL_VERSION="${CURL_VERSION:-8.18.0}"

SDK="${PS5_PAYLOAD_SDK:?set PS5_PAYLOAD_SDK}"
JOBS="$(nproc)"

if [ -d /usr/lib/llvm-18/bin ]; then
  export PATH="/usr/lib/llvm-18/bin:$PATH"
fi

work="$(mktemp -d)"
trap 'rm -rf -- "$work"' EXIT
cd "$work"

echo "== [1/8] PS5 Payload SDK ($SDK_REF — PS5 14.42+ kernel support)"
git clone --depth 1 --recurse-submodules --branch "$SDK_REF" https://github.com/ps5-payload-dev/sdk.git sdk-src
(
  cd sdk-src
  make -j"$JOBS"
  make DESTDIR="$SDK" install
)
test -x "$SDK/bin/prospero-clang" || { echo "PS5 Payload SDK did not install to $SDK"; exit 1; }
export PATH="$SDK/bin:$PATH"
mkdir -p "$SDK/target/include" "$SDK/target/lib"

echo "== [2/8] mbedTLS $MBEDTLS_VERSION (Zen 2 AES-NI/CLMUL + pthread thread-safety)"
wget -q -O mbedtls.tar.gz "https://github.com/Mbed-TLS/mbedtls/archive/refs/tags/v$MBEDTLS_VERSION.tar.gz"
tar xf mbedtls.tar.gz
(
  cd "mbedtls-$MBEDTLS_VERSION"
  # CRITICAL on PS5: enable pthread locking for multi-connection HTTPS + DoH,
  # and hardware AES-NI / PCLMULQDQ acceleration for PS5 AMD Zen 2!
  python3 scripts/config.py set MBEDTLS_THREADING_C
  python3 scripts/config.py set MBEDTLS_THREADING_PTHREAD
  python3 scripts/config.py set MBEDTLS_AESNI_C
  make CC=prospero-clang AR=prospero-ar RANLIB=prospero-ranlib CFLAGS="-O3 -march=znver2 -maes -mpclmul" lib -j"$JOBS" > /dev/null
  cp -R include/mbedtls include/psa "$SDK/target/include/"
  cp library/lib{mbedtls,mbedx509,mbedcrypto}.a "$SDK/target/lib/"
)

echo "== [3/8] zlib $ZLIB_VERSION (Zen 2 -O3)"
wget -q -O zlib.tar.gz "https://github.com/madler/zlib/releases/download/v$ZLIB_VERSION/zlib-$ZLIB_VERSION.tar.gz"
tar xf zlib.tar.gz
(
  cd "zlib-$ZLIB_VERSION"
  CC=prospero-clang AR=prospero-ar RANLIB=prospero-ranlib CFLAGS="-O3 -march=znver2" \
    ./configure --static --prefix="$SDK/target" > /dev/null
  make -j"$JOBS" libz.a > /dev/null
  cp zlib.h zconf.h "$SDK/target/include/"
  cp libz.a "$SDK/target/lib/"
)

echo "== [4/8] bzip2 $BZIP2_VERSION (Zen 2 -O3)"
wget -q -O bzip2.tar.gz "https://sourceware.org/pub/bzip2/bzip2-$BZIP2_VERSION.tar.gz"
tar xf bzip2.tar.gz
(
  cd "bzip2-$BZIP2_VERSION"
  make CC=prospero-clang AR=prospero-ar RANLIB=prospero-ranlib CFLAGS="-O3 -march=znver2 -D_FILE_OFFSET_BITS=64" libbz2.a -j"$JOBS" > /dev/null
  cp bzlib.h "$SDK/target/include/"
  cp libbz2.a "$SDK/target/lib/"
)

echo "== [5/8] xz / liblzma $XZ_VERSION (Zen 2 -O3)"
wget -q -O xz.tar.gz "https://github.com/tukaani-project/xz/releases/download/v$XZ_VERSION/xz-$XZ_VERSION.tar.gz"
tar xf xz.tar.gz
(
  cd "xz-$XZ_VERSION"
  CC=prospero-clang AR=prospero-ar NM=prospero-nm RANLIB=prospero-ranlib CFLAGS="-O3 -march=znver2" \
    ./configure --quiet --host=x86_64-pc-freebsd --prefix="$SDK/target" \
    --enable-static --disable-shared --disable-xz --disable-xzdec --disable-lzmadec \
    --disable-lzmainfo --disable-scripts --disable-doc --disable-nls
  make -C src/liblzma -j"$JOBS" > /dev/null
  make -C src/liblzma install > /dev/null
)

echo "== [6/8] zstd $ZSTD_VERSION (Zen 2 -O3)"
wget -q -O zstd.tar.gz "https://github.com/facebook/zstd/releases/download/v$ZSTD_VERSION/zstd-$ZSTD_VERSION.tar.gz"
tar xf zstd.tar.gz
(
  cd "zstd-$ZSTD_VERSION"
  make -C lib CC=prospero-clang AR=prospero-ar CFLAGS="-O3 -march=znver2 -DZSTD_DISABLE_ASM=1" libzstd.a -j"$JOBS" > /dev/null
  cp lib/zstd.h lib/zstd_errors.h "$SDK/target/include/"
  cp lib/libzstd.a "$SDK/target/lib/"
)

echo "== [7/8] libarchive $LIBARCHIVE_VERSION (Zen 2 -O3: ZIP/RAR4/RAR5/7Z/TAR/GZ/BZ2/XZ/ZST)"
wget -q -O libarchive.tar.gz "https://github.com/libarchive/libarchive/releases/download/v$LIBARCHIVE_VERSION/libarchive-$LIBARCHIVE_VERSION.tar.gz"
tar xf libarchive.tar.gz
(
  cd "libarchive-$LIBARCHIVE_VERSION"
  # Allow large RAR5 dictionaries up to 1 GB (common for multi-GB PS5 archives)
  if grep -q 'window_size > (64 \* 1024 \* 1024)' libarchive/archive_read_support_format_rar5.c; then
    sed -i 's/window_size > (64 \* 1024 \* 1024)/window_size > (1024 * 1024 * 1024)/' libarchive/archive_read_support_format_rar5.c
  fi
  CC=prospero-clang AR=prospero-ar NM=prospero-nm RANLIB=prospero-ranlib \
    CPPFLAGS="-I$SDK/target/include" LDFLAGS="-L$SDK/target/lib" CFLAGS="-O3 -march=znver2" \
    ./configure --quiet --host=x86_64-pc-freebsd --prefix="$SDK/target" \
    --enable-static --disable-shared \
    --disable-bsdtar --disable-bsdcpio --disable-bsdcat --disable-bsdunzip \
    --disable-acl --disable-xattr --without-iconv --without-xml2 --without-expat \
    --without-lzo2 --without-lz4 --without-nettle --without-openssl --without-cng \
    --with-mbedtls --with-zlib --with-bz2lib --with-lzma --with-zstd
  make -j"$JOBS" libarchive.la > /dev/null
  make install-libLTLIBRARIES install-includeHEADERS > /dev/null
  test -f "$SDK/target/lib/libarchive.a" || cp .libs/libarchive.a "$SDK/target/lib/"
  test -f "$SDK/target/include/archive.h" || cp libarchive/archive.h libarchive/archive_entry.h "$SDK/target/include/"
)

echo "== [8/8] libcurl $CURL_VERSION (Zen 2 optimized + mbedTLS AES-NI + zlib + DoH)"
wget -q -O curl.tar.xz "https://curl.se/download/curl-$CURL_VERSION.tar.xz"
tar xf curl.tar.xz
(
  cd "curl-$CURL_VERSION"
  CC=prospero-clang AR=prospero-ar NM=prospero-nm RANLIB=prospero-ranlib \
    CFLAGS="-O3 -march=znver2" \
    CPPFLAGS="-I$SDK/target/include" LDFLAGS="-L$SDK/target/lib" \
    ./configure --quiet --prefix="$SDK/target" --host=x86_64-pc-freebsd \
    --enable-static --disable-shared \
    --with-mbedtls="$SDK/target" --with-zlib="$SDK/target" \
    --without-openssl --without-libpsl --without-zstd --without-brotli --without-nghttp2 \
    --disable-docs --disable-ftp --disable-ldap --disable-ldaps --disable-rtsp \
    --disable-proxy --disable-dict --disable-telnet --disable-tftp --disable-pop3 \
    --disable-imap --disable-smb --disable-smtp --disable-gopher --disable-mqtt
  make -C lib -j"$JOBS" > /dev/null
  make -C lib install > /dev/null
  make -C include install > /dev/null
)

for lib in libcurl.a libarchive.a libmbedtls.a libmbedx509.a libmbedcrypto.a libz.a libbz2.a liblzma.a libzstd.a; do
  test -f "$SDK/target/lib/$lib" || { echo "Missing expected library: $lib"; exit 1; }
done
echo "== PS5 14.42+ SDK & static libraries ready in $SDK"
