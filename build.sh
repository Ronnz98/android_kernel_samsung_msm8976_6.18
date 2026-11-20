#!/bin/bash
# SM-T813 (gts210vewifi) 6.18 kernel build script.
# Modelled on build_msm8976_kernel.sh from the stock 3.10 tree:
#   FUNC_BUILD_KERNEL -> FUNC_BUILD_DTIMAGE_TARGET -> FUNC_MKBOOTIMG
#
# Usage: ./build.sh [options] [target]
#   target:  gts210vewifi (default) | clean | menuconfig | savedefconfig
#   -o DIR   kernel out dir    (default: /media/asus/omel/k618-out/gts210vewifi)
#   -r FILE  ramdisk for boot.img (default: none, only Image.gz + dt.img are made)
#   -j N     jobs              (default: nproc)
#   -c DIR   clang bin dir     (default: lineage prebuilts clang-r596125)
#   -p       apply patches/ series first (git am, skips already applied)
#   -E       append SEANDROIDENFORCE to boot.img (like the 3.10 -E option)
#   -k       keep going (make -k), useful for collecting all build errors

BUILD_WHERE=$(cd "$(dirname "$0")" && pwd)
BUILD_KERNEL_DIR=$BUILD_WHERE
LINEAGE_TOP=$(cd "$BUILD_KERNEL_DIR/../../.." && pwd)

PRODUCT_NAME=gts210vewifi
BUILD_KERNEL_OUT_DIR=/media/asus/omel/k618-out/$PRODUCT_NAME
CLANG_DIR=$LINEAGE_TOP/prebuilts/clang/host/linux-x86/clang-r596125/bin
BUILD_JOB_NUMBER=$(nproc)
RAMDISK=
APPLY_PATCHES=
SEANDROID_OPTION=
KEEP_GOING=

while getopts "o:r:j:c:pEk" flag; do
	case $flag in
	o) BUILD_KERNEL_OUT_DIR=$OPTARG ;;
	r) RAMDISK=$OPTARG ;;
	j) BUILD_JOB_NUMBER=$OPTARG ;;
	c) CLANG_DIR=$OPTARG ;;
	p) APPLY_PATCHES=1 ;;
	E) SEANDROID_OPTION=-E ;;
	k) KEEP_GOING=-k ;;
	*) sed -n '2,17p' "$0"; exit 1 ;;
	esac
done
shift $((OPTIND-1))
BUILD_COMMAND=${1:-gts210vewifi}

# Same as BoardConfigCommon.mk / the stock 3.10 script
BOARD_KERNEL_BASE=0x80000000
BOARD_KERNEL_PAGESIZE=2048
BOARD_KERNEL_TAGS_OFFSET=0x01E00000
BOARD_RAMDISK_OFFSET=0x02000000
BOARD_NAME=FPRPG21W000KU
BOARD_KERNEL_CMDLINE="console=null androidboot.hardware=qcom androidboot.wificountrycode=00 msm_rtb.filter=0x237 ehci-hcd.park=3 androidboot.bootdevice=7824900.sdhci lpm_levels.sleep_disabled=1 earlyprintk"

KERNEL_DEFCONFIG=gki_defconfig
KERNEL_FRAGMENTS="gts210vewifi_gki.fragment gts210vewifi_kgsl.fragment gts210vewifi_pmic.fragment gts210vewifi_power.fragment gts210vewifi_input.fragment gts210vewifi_display.fragment gts210vewifi_camera.fragment gts210vewifi_vendor.fragment"

PRODUCT_OUT=$BUILD_KERNEL_OUT_DIR/product
KERNEL_ZIMG=$BUILD_KERNEL_OUT_DIR/arch/arm64/boot/Image.gz
INSTALLED_DTIMAGE_TARGET=$PRODUCT_OUT/dt.img
DTBTOOL=$BUILD_KERNEL_OUT_DIR/host/dtbToolLineage
DTBTOOL_SRC=$LINEAGE_TOP/system/tools/dtbtool/dtbtool.c

export PATH=$CLANG_DIR:$PATH
MAKE_ARGS="-C $BUILD_KERNEL_DIR O=$BUILD_KERNEL_OUT_DIR ARCH=arm64 LLVM=1 LLVM_IAS=1"

FUNC_APPLY_PATCHES()
{
	echo "START : FUNC_APPLY_PATCHES"
	cd "$BUILD_KERNEL_DIR" || exit 1
	for p in $(cat patches/series); do
		if git apply --check "patches/$p" 2>/dev/null; then
			git am -q --3way "patches/$p" || { git am --abort; exit 1; }
			echo "  applied $p"
		else
			echo "  skip    $p (already applied or does not apply)"
		fi
	done
}

FUNC_DEFCONFIG()
{
	mkdir -p "$BUILD_KERNEL_OUT_DIR"
	local frags=
	for f in $KERNEL_FRAGMENTS; do
		[ -f "$BUILD_KERNEL_DIR/arch/arm64/configs/$f" ] && \
			frags="$frags $BUILD_KERNEL_DIR/arch/arm64/configs/$f"
	done
	make $MAKE_ARGS $KERNEL_DEFCONFIG || exit 1
	# merge_config.sh is what kleaf/Lineage do for *.fragment files
	(cd "$BUILD_KERNEL_OUT_DIR" && \
		ARCH=arm64 LLVM=1 "$BUILD_KERNEL_DIR/scripts/kconfig/merge_config.sh" \
		-m -O "$BUILD_KERNEL_OUT_DIR" .config $frags) || exit 1
	make $MAKE_ARGS olddefconfig || exit 1
}

FUNC_BUILD_KERNEL()
{
	echo "=============================================="
	echo "START : FUNC_BUILD_KERNEL ($PRODUCT_NAME)"
	echo "out dir   : $BUILD_KERNEL_OUT_DIR"
	echo "defconfig : $KERNEL_DEFCONFIG $KERNEL_FRAGMENTS"
	echo "=============================================="
	rm -f "$BUILD_KERNEL_OUT_DIR"/arch/arm64/boot/dts/qcom/*.dtb
	FUNC_DEFCONFIG
	make $MAKE_ARGS -j"$BUILD_JOB_NUMBER" $KEEP_GOING Image.gz dtbs modules || exit 1
	mkdir -p "$PRODUCT_OUT/modules"
	make $MAKE_ARGS INSTALL_MOD_PATH="$PRODUCT_OUT/modules" INSTALL_MOD_STRIP=1 \
		modules_install >/dev/null || exit 1
	echo "END   : FUNC_BUILD_KERNEL"
}

FUNC_BUILD_DTIMAGE_TARGET()
{
	echo "START : FUNC_BUILD_DTIMAGE_TARGET"
	mkdir -p "$PRODUCT_OUT" "$(dirname "$DTBTOOL")" "$PRODUCT_OUT/dtbs"
	if ! [ -x "$DTBTOOL" ]; then
		[ -f "$DTBTOOL_SRC" ] || { echo "no $DTBTOOL_SRC"; exit 1; }
		cc -O2 -o "$DTBTOOL" "$DTBTOOL_SRC" || exit 1
	fi
	rm -f "$PRODUCT_OUT"/dtbs/*.dtb
	cp "$BUILD_KERNEL_OUT_DIR"/arch/arm64/boot/dts/qcom/msm8976-samsung-gts210vewifi*.dtb \
		"$PRODUCT_OUT/dtbs/" || exit 1
	"$DTBTOOL" -o "$INSTALLED_DTIMAGE_TARGET" -s $BOARD_KERNEL_PAGESIZE \
		-p "$BUILD_KERNEL_OUT_DIR/scripts/dtc/" "$PRODUCT_OUT/dtbs/" || exit 1
	chmod a+r "$INSTALLED_DTIMAGE_TARGET"
	echo "END   : FUNC_BUILD_DTIMAGE_TARGET ($INSTALLED_DTIMAGE_TARGET)"
}

FUNC_MKBOOTIMG()
{
	if [ -z "$RAMDISK" ]; then
		echo "No ramdisk (-r), skipping boot.img. Kernel: $KERNEL_ZIMG"
		return
	fi
	echo "START : FUNC_MKBOOTIMG"
	MKBOOTIMGTOOL=$(command -v mkbootimg || echo "$LINEAGE_TOP/system/tools/mkbootimg/mkbootimg.py")
	"$MKBOOTIMGTOOL" --kernel "$KERNEL_ZIMG" \
		--ramdisk "$RAMDISK" \
		--dt "$INSTALLED_DTIMAGE_TARGET" \
		--output "$PRODUCT_OUT/boot.img" \
		--cmdline "$BOARD_KERNEL_CMDLINE" \
		--base $BOARD_KERNEL_BASE \
		--pagesize $BOARD_KERNEL_PAGESIZE \
		--ramdisk_offset $BOARD_RAMDISK_OFFSET \
		--tags_offset $BOARD_KERNEL_TAGS_OFFSET \
		--board $BOARD_NAME || exit 1
	[ "$SEANDROID_OPTION" == "-E" ] && echo -n "SEANDROIDENFORCE" >> "$PRODUCT_OUT/boot.img"
	(cd "$PRODUCT_OUT" && tar cf boot_${PRODUCT_NAME}.tar boot.img)
	echo "END   : FUNC_MKBOOTIMG ($PRODUCT_OUT/boot_${PRODUCT_NAME}.tar)"
}

case $BUILD_COMMAND in
clean)
	rm -rf "$BUILD_KERNEL_OUT_DIR"; exit 0 ;;
menuconfig|savedefconfig)
	FUNC_DEFCONFIG; make $MAKE_ARGS $BUILD_COMMAND; exit $? ;;
gts210vewifi) ;;
*)
	sed -n '2,17p' "$0"; exit 1 ;;
esac

mkdir -p "$BUILD_KERNEL_OUT_DIR"
(
	START_TIME=$(date +%s)
	[ -n "$APPLY_PATCHES" ] && FUNC_APPLY_PATCHES
	FUNC_BUILD_KERNEL
	FUNC_BUILD_DTIMAGE_TARGET
	FUNC_MKBOOTIMG
	END_TIME=$(date +%s)
	echo "Total compile time is $((END_TIME-START_TIME)) seconds"
) 2>&1 | tee "$BUILD_KERNEL_OUT_DIR/build.log"
exit ${PIPESTATUS[0]}
