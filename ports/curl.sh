#!/bin/sh
# curl 8.11 with Mbed TLS and zlib: the fetcher of the browser. CA bundle: /etc/ssl/cert.pem (curl.se's).
. "$(dirname "$0")/lib.sh"
need zlib
need mbedtls
fetch https://curl.se/download/curl-8.11.1.tar.xz c7ca7db48b0909743eaef34250da02c19bc61d4f1dcedd6603f109409536ab56
fetch https://curl.se/ca/cacert-2024-11-26.pem bb1782d281fe60d4a2dcf41bc229abe3e46c280212597d4abcc25bddf667739b
unpack curl-8.11.1.tar.xz curl && cd "$WORK/curl"
autotools --with-mbedtls="$SYSROOT" --with-zlib="$SYSROOT" --without-libpsl --without-brotli --without-zstd \
    --without-nghttp2 --without-libidn2 --without-libssh2 --disable-ldap --disable-rtsp --disable-dict --disable-telnet \
    --disable-tftp --disable-pop3 --disable-imap --disable-smtp --disable-gopher --disable-mqtt --disable-manual \
    --disable-threaded-resolver --disable-ipv6 --disable-docs --disable-ntlm --disable-unix-sockets \
    --with-ca-bundle=/etc/ssl/cert.pem
mkdir -p "$SYSROOT/share/ssl" && cp "$SRC/cacert-2024-11-26.pem" "$SYSROOT/share/ssl/cert.pem"
mark curl
