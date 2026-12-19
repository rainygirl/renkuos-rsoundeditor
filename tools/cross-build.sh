#!/bin/sh
# Cross-compiles R Sound Editor on a workstation with Docker and leaves
# dist/<arch>/RSoundEditor, resources attached. Uses the RenkuOS build trees
# in local containers, as R Memo's tools/cross-build.sh does:
#
#   tools/cross-build.sh arm64      gcc 13, the arm64 tree
#   tools/cross-build.sh x86_gcc2   the 32-bit hybrid tree, with
#                                   its secondary-architecture gcc 13: that is
#                                   what the rsoundeditor_x86 package ships
#
# Only the cross compilers run in the build trees' containers, in a work
# folder under /tmp. rc and xres (the arm64 tree's host tools) run with a
# private copy of their libraries whose attribute emulation points at an
# empty folder of this run, so the trees' shared attribute databases are
# neither read nor written.
#
#   ARM64_CONTAINER   container with the arm64 build tree
#   ARM64_GENERATED   its generated.arm64 folder
#   X86_CONTAINER     container with the x86_gcc2 hybrid build tree
#   X86_GENERATED     its generated folder
#
# These come from the environment or from tools/local.env, which is not
# tracked (copy tools/local.env.example).
set -e

ARCH="$1"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$HERE/dist/$ARCH"

[ -f "$HERE/tools/local.env" ] && . "$HERE/tools/local.env"
: "${ARM64_CONTAINER:?set it in tools/local.env (see tools/local.env.example)}"
: "${ARM64_GENERATED:?set it in tools/local.env}"
if [ "$ARCH" = x86_gcc2 ]; then
	: "${X86_CONTAINER:?set it in tools/local.env}"
	: "${X86_GENERATED:?set it in tools/local.env}"
fi

CXXFLAGS="-O2 -Wall -Wno-multichar"
LIBS="-lbe -lmedia -ltracker -lstdc++"

require_container() {
	docker exec "$1" true 2>/dev/null \
		|| { echo "container '$1' is not running" >&2; exit 1; }
}

source_tar() {
	( cd "$HERE" && COPYFILE_DISABLE=1 tar --no-xattrs -cf - \
		RSoundEditor.cpp AudioCore.h WavFile.h )
}

case "$ARCH" in
arm64|x86_gcc2) ;;
*)
	echo "usage: $0 arm64|x86_gcc2" >&2
	exit 1
	;;
esac

mkdir -p "$OUT"
rm -f "$OUT/RSoundEditor"

case "$ARCH" in
arm64)
	require_container "$ARM64_CONTAINER"
	G="$ARM64_GENERATED"
	P="$G/objects/haiku/arm64/packaging/packages_build/minimum"
	source_tar | docker exec -i "$ARM64_CONTAINER" sh -c "
		set -e
		W=/tmp/rsoundeditor-cross-\$\$
		mkdir -p \$W/sysroot/boot/system && cd \$W && tar xf -
		ln -sfn $P/hpkg_-haiku_devel.hpkg/contents/develop \$W/sysroot/boot/system/develop
		SYSLIBS=\$(ls -d $G/build_packages/gcc_syslibs-*-arm64/lib | head -1)
		CXX=\"$G/cross-tools-arm64/bin/aarch64-unknown-haiku-g++ --sysroot=\$W/sysroot\"
		\$CXX $CXXFLAGS -o RSoundEditor RSoundEditor.cpp -Xlinker -soname=_APP_ \
			-L$P/hpkg_-haiku.hpkg/contents/lib -L\$SYSLIBS $LIBS >&2
		tar cf - RSoundEditor; cd /; rm -rf \$W" \
		| tar xf - -C "$OUT"
	;;
x86_gcc2)
	require_container "$X86_CONTAINER"
	G="$X86_GENERATED"
	P="$G/objects/haiku/x86_gcc2/packaging/packages_build/regular"
	source_tar | docker exec -i "$X86_CONTAINER" sh -c "
		set -e
		W=/tmp/rsoundeditor-cross-\$\$; mkdir -p \$W && cd \$W && tar xf -
		SYSLIBS=\$(ls -d $G/build_packages/gcc_x86_syslibs-13* | head -1)
		SYSDEVEL=\$(ls -d $G/build_packages/gcc_x86_syslibs_devel-13* | head -1)
		S=\$W/sysroot/boot/system
		mkdir -p \$S/develop/lib
		ln -sfn $P/hpkg_-haiku_devel.hpkg/contents/develop/headers \$S/develop/headers
		cp -a $P/hpkg_-haiku_x86_devel.hpkg/contents/develop/lib/x86 \$S/develop/lib/
		ln -sfn $P/hpkg_-haiku_x86.hpkg/contents/lib \$S/lib
		X86DEV=$P/hpkg_-haiku_x86_devel.hpkg/contents/develop
		CXX=\"$G/cross-tools-x86/bin/i586-pc-haiku-g++ --sysroot=\$S/../..\"
		\$CXX -c RSoundEditor.cpp $CXXFLAGS -I\$X86DEV/headers -o RSoundEditor.o >&2
		\$CXX -o RSoundEditor RSoundEditor.o -Xlinker -soname=_APP_ \
			-B\$S/develop/lib/x86/ -L\$S/develop/lib/x86 \
			-L\$SYSDEVEL/develop/lib/x86 -L\$SYSLIBS/lib/x86 \
			$LIBS -lgcc_s >&2
		tar cf - RSoundEditor; cd /; rm -rf \$W" \
		| tar xf - -C "$OUT"
	;;
esac

[ -s "$OUT/RSoundEditor" ] \
	|| { echo "$0: building RSoundEditor for $ARCH failed" >&2; exit 1; }

# Signature, flags, version, file types and icon, with the arm64 tree's host
# rc/xres (they work on a Haiku ELF of any architecture).
require_container "$ARM64_CONTAINER"
( cd "$HERE" && COPYFILE_DISABLE=1 tar --no-xattrs -cf - RSoundEditor.rdef \
	-C "$OUT" RSoundEditor ) \
	| docker exec -i "$ARM64_CONTAINER" sh -c "
		set -e
		W=/tmp/rsoundeditor-res-\$\$; mkdir -p \$W/x && cd \$W/x && tar xf -
		mkdir \$W/lib && cp $ARM64_GENERATED/objects/linux/lib/*.so \$W/lib/
		old=\$(grep -ao '/[[:alnum:]/._-]*/attributes' \$W/lib/libroot_build.so | head -1)
		new=\$W/a; while [ \${#new} -lt \${#old} ]; do new=\${new}a; done
		[ -n \"\$old\" ] && [ \${#new} -eq \${#old} ] \
			|| { echo \"cannot redirect \$old\" >&2; exit 1; }
		OLD=\$old NEW=\$new perl -0777 -pi -e 's/\\Q\$ENV{OLD}\\E\\0/\$ENV{NEW}\\0/' \$W/lib/libroot_build.so
		grep -q \"\$new\" \$W/lib/libroot_build.so && mkdir \"\$new\"
		export LD_LIBRARY_PATH=\$W/lib
		T=$ARM64_GENERATED/objects/linux/arm64/release/tools
		RC=\$T/rc/rc; [ -x \$RC ] || RC=\$T/rc
		\$RC -o RSoundEditor.rsrc RSoundEditor.rdef >&2
		\$T/xres -o RSoundEditor RSoundEditor.rsrc >&2
		tar cf - RSoundEditor; cd /; rm -rf \$W" \
	| tar xf - -C "$OUT"
chmod +x "$OUT/RSoundEditor"
file "$OUT/RSoundEditor"
