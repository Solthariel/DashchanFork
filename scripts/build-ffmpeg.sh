#!/bin/bash
# Builds video player libraries which are packaged into the APK (no "webm" extension required).
#
# FFmpeg 8.1 with dav1d 1.5. The player is compiled against headers installed by this script
# (<output_dir>/include/<abi>), headers in jni/src/player/ffmpeg are FFmpeg 4.3 ones and are used only
# with libraries from the old "webm" extension. Compared to the old extension this build adds:
# AVI demuxer, HEVC, MPEG-4 part 2 (Xvid/DivX), H.263, MPEG-2, MJPEG, AC-3/E-AC-3, MP2, FLAC, ALAC, PCM,
# parsers and Android MediaCodec (hardware) decoders for H.264, HEVC, VP9 and AV1.
#
# Libraries are built with a modern NDK for API 21: MediaCodec support of FFmpeg 8 needs NDK media headers,
# which exist only since Android 5.0, so the built-in player requires Android 5.0 or newer.
#
# Usage: ANDROID_NDK_HOME=/path/to/ndk/26.3.11579264 scripts/build-ffmpeg.sh [output_dir]
# Requires: curl, tar, xz, make, meson, ninja, pkg-config.
# Output: <output_dir>/<abi>/lib*.so and <output_dir>/include/<abi>
set -e

root="$(cd "$(dirname "$0")/.." && pwd)"
out="${1:-$root/native-libs/ffmpeg}"
work="${FFMPEG_WORK_DIR:-$root/native-libs/.work}"
abis="${NATIVE_ABIS:-arm64-v8a armeabi-v7a x86}"
FFMPEG_VERSION='8.1.3'
DAV1D_VERSION='1.5.3'
API=21

[ -n "$ANDROID_NDK_HOME" ] || { echo 'ANDROID_NDK_HOME is not defined' >&2; exit 1; }
toolchain="$ANDROID_NDK_HOME/toolchains/llvm/prebuilt/linux-x86_64"
[ -d "$toolchain" ] || { echo "NDK toolchain not found: $toolchain" >&2; exit 1; }
for tool in llvm-ar llvm-nm llvm-ranlib llvm-strip llvm-readelf; do
	[ -x "$toolchain/bin/$tool" ] || { echo "NDK r23 or newer is required, $tool not found" >&2; exit 1; }
done
for tool in curl tar xz make meson ninja pkg-config; do
	command -v "$tool" > /dev/null || { echo "$tool is required" >&2; exit 1; }
done
cores="$(nproc 2>/dev/null || echo 4)"

mkdir -p "$work" "$out"
ffmpeg_src="$work/ffmpeg-$FFMPEG_VERSION"
dav1d_src="$work/dav1d-$DAV1D_VERSION"
[ -f "$ffmpeg_src/configure" ] || {
	rm -rf "$ffmpeg_src"
	curl -fL "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VERSION.tar.xz" | tar -C "$work" -xJ
}
[ -f "$dav1d_src/meson.build" ] || {
	rm -rf "$dav1d_src"
	curl -fL "https://downloads.videolan.org/videolan/dav1d/$DAV1D_VERSION/dav1d-$DAV1D_VERSION.tar.xz" | tar -C "$work" -xJ
}

ffmpeg_options=(
	'--enable-cross-compile'
	'--target-os=android'
	'--enable-pic'
	'--disable-static'
	'--enable-shared'
	'--disable-symver'
	'--disable-debug'
	'--disable-doc'
	'--disable-everything'
	'--disable-programs'
	'--disable-avfilter'
	'--disable-avdevice'
	'--disable-vulkan'
	'--enable-avcodec'
	'--enable-avformat'
	'--enable-swresample'
	'--enable-swscale'
	'--enable-jni'
	'--enable-mediacodec'
	'--enable-libdav1d'
	'--enable-demuxer=matroska,mov,avi'
	'--enable-decoder=vp8,vp9,libdav1d,h264,hevc,mpeg4,h263,mpeg2video,mpeg1video,mjpeg'
	'--enable-decoder=h264_mediacodec,hevc_mediacodec,vp9_mediacodec,av1_mediacodec'
	'--enable-decoder=vorbis,opus,aac,aac_latm,mp3,mp2,ac3,eac3,flac,alac'
	'--enable-decoder=pcm_s16le,pcm_s16be,pcm_s24le,pcm_s32le,pcm_f32le,pcm_u8,pcm_alaw,pcm_mulaw,adpcm_ima_wav,adpcm_ms'
	'--enable-parser=h264,hevc,mpeg4video,mpegvideo,vp8,vp9,av1,aac,aac_latm,ac3,mpegaudio,vorbis,opus,flac,mjpeg'
	'--enable-bsf=h264_mp4toannexb,hevc_mp4toannexb,vp9_superframe_split,mpeg4_unpack_bframes'
)

for abi in $abis; do
	case "$abi" in
		arm64-v8a) clang='aarch64-linux-android'
			arch='aarch64'; cpu='armv8-a'; family='aarch64'; cflags=''; arch_options=('--enable-neon'); dav1d_asm='true' ;;
		armeabi-v7a) clang='armv7a-linux-androideabi'
			arch='arm'; cpu='armv7-a'; family='arm'; cflags='-mfpu=neon -mfloat-abi=softfp'; arch_options=('--enable-neon'); dav1d_asm='true' ;;
		x86) clang='i686-linux-android'
			arch='x86'; cpu='i686'; family='x86'; cflags=''; arch_options=('--disable-asm'); dav1d_asm='false' ;;
		*) echo "Unsupported ABI $abi" >&2; exit 1 ;;
	esac
	cc="$toolchain/bin/$clang$API-clang"
	[ -x "$cc" ] || { echo "Compiler not found: $cc" >&2; exit 1; }
	prefix="$work/prefix-$abi"
	rm -rf "$prefix" "$work/dav1d-build-$abi" "$work/ffmpeg-build-$abi"
	mkdir -p "$prefix" "$work/ffmpeg-build-$abi"

	echo "=== dav1d $abi"
	cat > "$work/cross-$abi.txt" << CROSS
[binaries]
c = '$cc'
ar = '$toolchain/bin/llvm-ar'
strip = '$toolchain/bin/llvm-strip'

[host_machine]
system = 'android'
cpu_family = '$family'
cpu = '$cpu'
endian = 'little'
CROSS
	meson setup "$work/dav1d-build-$abi" "$dav1d_src" --cross-file "$work/cross-$abi.txt" \
		--prefix="$prefix" --libdir=lib --buildtype=release --default-library=static \
		-Denable_tools=false -Denable_tests=false -Denable_asm="$dav1d_asm" -Db_pie=false
	ninja -C "$work/dav1d-build-$abi" install

	echo "=== FFmpeg $abi"
	(
		cd "$work/ffmpeg-build-$abi"
		PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig" PKG_CONFIG_PATH='' "$ffmpeg_src/configure" \
			--prefix="$prefix" --arch="$arch" --cpu="$cpu" --cc="$cc" \
			--ar="$toolchain/bin/llvm-ar" --nm="$toolchain/bin/llvm-nm" \
			--ranlib="$toolchain/bin/llvm-ranlib" --strip="$toolchain/bin/llvm-strip" \
			--sysroot="$toolchain/sysroot" --pkg-config=pkg-config --pkg-config-flags=--static \
			--extra-cflags="-O3 -fPIC $cflags" --extra-ldflags="-Wl,--build-id=none" \
			"${ffmpeg_options[@]}" "${arch_options[@]}" || { tail -n 80 ffbuild/config.log; exit 1; }
		# Decoders are listed in config_components.mak, libraries in config.mak
		configs="$(cat ffbuild/config.mak ffbuild/config_components.mak 2> /dev/null || true)"
		for config in LIBDAV1D MEDIACODEC H264_MEDIACODEC_DECODER HEVC_MEDIACODEC_DECODER \
				VP9_MEDIACODEC_DECODER AV1_MEDIACODEC_DECODER LIBDAV1D_DECODER; do
			if ! printf '%s\n' "$configs" | grep -q "^CONFIG_$config=yes"; then
				grep -n -i -B2 -A6 'mediandk\|dav1d' ffbuild/config.log | tail -n 60
				echo "FFmpeg is configured without $config" >&2
				exit 1
			fi
		done
		PKG_CONFIG_LIBDIR="$prefix/lib/pkgconfig" make -j"$cores"
		make install
	)

	mkdir -p "$out/$abi"
	for library in avutil swresample swscale avcodec avformat; do
		so="$prefix/lib/lib$library.so"
		cp -L "$so" "$out/$abi/lib$library.so"
		soname="$("$toolchain/bin/llvm-readelf" -d "$out/$abi/lib$library.so" | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p')"
		[ "$soname" = "lib$library.so" ] || { echo "Unexpected SONAME '$soname' of lib$library.so" >&2; exit 1; }
		"$toolchain/bin/llvm-strip" --strip-unneeded "$out/$abi/lib$library.so"
		echo "lib$library.so needs: $("$toolchain/bin/llvm-readelf" -d "$out/$abi/lib$library.so" |
			sed -n 's/.*(NEEDED).*\[\(.*\)\].*/\1/p' | tr '\n' ' ')"
	done
	rm -rf "$out/include/$abi"
	mkdir -p "$out/include/$abi"
	for library in avutil swresample swscale avcodec avformat; do
		cp -R "$prefix/include/lib$library" "$out/include/$abi/"
	done
done
echo "Libraries are written to $out"
