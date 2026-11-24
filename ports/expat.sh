#!/bin/sh
. "$(dirname "$0")/lib.sh"
need musl
fetch https://github.com/libexpat/libexpat/releases/download/R_2_6_4/expat-2.6.4.tar.xz a695629dae047055b37d50a0ff4776d1d45d0a4c842cf4ccee158441f55ff7ee
unpack expat-2.6.4.tar.xz expat && cd "$WORK/expat"
autotools --without-docbook --without-examples --without-tests --without-xmlwf
mark expat
