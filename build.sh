#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eo pipefail
shopt -s nullglob
host_system=$(uname -s)
if [[ $host_system != Darwin ]]; then
    printf '%s\n' 'build.sh 仅支持 macOS (Darwin)' >&2
    exit 1
fi
if (($# == 0)); then
    set -- --help
fi
ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
cd "$ROOT"
device= version= output_base= ipsw= mode=build
release=RELEASE
phase_selected=false
while (($#)); do
    if [[ $1 == --*=* ]]; then
        set -- "${1%%=*}" "${1#*=}" "${@:2}"
    fi
    case $1 in
        --device|-d|--version|-v|--release|-r|--output|-O|--ipsw)
            [[ $# -ge 2 && -n $2 && $2 != -* ]] || { printf '缺少参数：%s\n' "$1" >&2; exit 1; }
            case $1 in
                --device|-d) device=$2;; --version|-v) version=$2;;
                --release|-r) release=$(printf '%s' "$2" | tr '[:lower:]' '[:upper:]');;
                --output|-O) output_base=$2;; --ipsw) ipsw=$2;;
            esac
            shift 2;;
        --all|-a) device=all; shift;;
        --list|--package|--clean|-C)
            if "$phase_selected"; then printf '只能选择一个构建或清理阶段\n' >&2; exit 1; fi
            case $1 in
                -C) mode=clean;; *) mode=${1#--};;
            esac
            phase_selected=true; shift;;
        --help|-h)
            printf '%s\n' \
                'Usage: ./build.sh --device DEV [options]' \
                '  --device DEV, -d DEV       Device name' \
                '  --all, -a                  Process all devices sequentially' \
                '  --version ID, -v ID        OS build target; prompt if multiple targets exist' \
                '  --release MODE, -r MODE    RELEASE (default) or DEBUG' \
                '  --output DIR, -O DIR       Output root (default: device manifest)' \
                '  --clean, -C                Remove outputs for the selected target' \
                '  --list                     List devices and versions' \
                '  --ipsw FILE                Use a local restore IPSW instead of the download cache' \
                '  --package                  Reuse a built kernel and patched XNU to package watchOS' \
                '  --help, -h                 Show this help' \
                '' \
                'macOS: prepare sources, build XNU, prelink and package configured images.' >&2
            exit 0;;
        --) shift; (($# == 0)) || { printf '不接受位置参数\n' >&2; exit 1; };;
        *) printf '未知参数：%s\n' "$1" >&2; exit 1;;
    esac
done
case $release in
    DEBUG) variant=debug;;
    RELEASE) variant=release;;
    *) printf '不支持的构建类型：%s；可选 DEBUG、RELEASE\n' "$release" >&2; exit 1;;
esac
if [[ $device == */* ]]; then
    printf '设备参数只接受设备名，不接受 OEM/DEVICE：%s\n' "$device" >&2
    exit 1
fi
host_output=${output_base:-$ROOT/out}/host/$host_system-$(uname -m)
mkdir -p "$host_output"
host_output=$(cd "$host_output" && pwd)
make -C "$ROOT/tools" OUT="$host_output" >&2
XNU_PRELINK=$host_output/xnu_prelink
scratch=$(mktemp -d "$host_output/.build.XXXXXX")
image_disk= candidate_directory=
cleanup() {
    if [[ -n $image_disk ]]; then hdiutil detach "$image_disk" >&2 || return 1; fi
    if [[ -n $candidate_directory ]]; then rm -rf -- "${candidate_directory:?}"; fi
    rm -rf -- "${scratch:?}"
}
trap cleanup EXIT
args=()
read_args() {
    "$@" > "$scratch/args"
    args=()
    while IFS= read -r -d '' value; do args+=("$value"); done < "$scratch/args"
}
select_value() {
    local label=$1 requested=$2 answer entry index=0
    shift 2
    if [[ -n $requested ]]; then
        for entry in "$@"; do if [[ $entry == "$requested" ]]; then selected=$entry; return; fi; done
        printf '不支持的%s：%s\n' "$label" "$requested" >&2; exit 1
    fi
    if (($# == 1)); then selected=$1; return; fi
    [[ -t 2 && $# -gt 0 ]] || { printf '请指定%s\n' "$label" >&2; exit 1; }
    for entry in "$@"; do index=$((index + 1)); printf '%d. %s\n' "$index" "$entry" >&2; done
    printf '选择%s：' "$label" >&2
    IFS= read -r answer < /dev/tty
    index=0
    for entry in "$@"; do index=$((index + 1)); if [[ $answer == "$entry" || $answer == "$index" ]]; then selected=$entry; return; fi; done
    printf '选择无效：%s\n' "$answer" >&2; exit 1
}
devices=()
device_ids=()
for manifest in "$ROOT"/device/*/*/version.json; do
    identifier=${manifest#"$ROOT/device/"}; identifier=${identifier%/version.json}
    name=${identifier##*/}
    for existing in "${devices[@]}"; do
        [[ $existing != "$name" ]] || { printf '设备名重复：%s\n' "$name" >&2; exit 1; }
    done
    devices+=("$name")
    device_ids+=("$identifier")
done
if [[ $mode == list ]]; then
    printf '['; separator=
    for ((index=0; index<${#devices[@]}; index++)); do
        name=${devices[index]}
        manifest=$ROOT/device/${device_ids[index]}/version.json
        soc=$("$XNU_PRELINK" config query "$manifest" /soc json)
        targets=$("$XNU_PRELINK" config query "$manifest" /versions json)
        printf '%s{"device":"%s","soc":%s,"versions":%s}' "$separator" "$name" "$soc" "$targets"
        separator=,
    done
    printf ']\n'; exit 0
fi
if [[ $device == all ]]; then
    for name in "${devices[@]}"; do
        command=("$ROOT/build.sh" --device "$name" --release "$release")
        [[ $mode == build ]] || command+=("--$mode")
        [[ -z $version ]] || command+=(--version "$version")
        [[ -z $output_base ]] || command+=(--output "$output_base")
        [[ -z $ipsw ]] || command+=(--ipsw "$ipsw")
        "${command[@]}"
    done
    exit 0
fi
select_value 设备 "$device" "${devices[@]}"; device=$selected
for ((index=0; index<${#devices[@]}; index++)); do
    if [[ ${devices[index]} == "$device" ]]; then device=${device_ids[index]}; break; fi
done
manifest=$ROOT/device/$device/version.json
versions=(); length=$("$XNU_PRELINK" config query "$manifest" /versions count)
for ((index=0; index<length; index++)); do versions+=("$("$XNU_PRELINK" config query "$manifest" /versions/$index/id raw)"); done
select_value '系统构建目标' "$version" "${versions[@]}"; version=$selected
target_index=0
for ((index=0; index<length; index++)); do [[ ${versions[index]} != "$version" ]] || target_index=$index; done
read_args "$XNU_PRELINK" config query "$manifest" /versions/$target_index/variants args
select_value 构建类型 "$variant" "${args[@]}"; variant=$selected
"$XNU_PRELINK" config resolve "$ROOT" "$device" "$version" "$variant" "$output_base" > "$scratch/config.json"
config=$scratch/config.json
query() { "$XNU_PRELINK" config query "$config" "$@"; }
output=$(query /paths/output raw)
if [[ $mode == clean ]]; then
    clean_paths=("$output")
    clean_root=$(cd "$host_output/../.." && pwd)
    "$XNU_PRELINK" config set "$config" output "$clean_root"
    for path in "${clean_paths[@]}"; do "$XNU_PRELINK" config guard "$config" "$path"; done
    printf '清理以下目录：\n' >&2
    printf '%s\n' "${clean_paths[@]}" >&2
    rm -rf -- "${clean_paths[@]}"
    printf '{"phase":"%s"}\n' "$mode"
    exit 0
fi
mkdir -p "$output"
if [[ $mode != package ]]; then
    mv "$config" "$output/build-config.json"
    config=$output/build-config.json
fi
run() { printf '%q ' "$@" >&2; printf '\n' >&2; "$@" >&2; }
command_for() { read_args "$XNU_PRELINK" config query "$config" "$1" args "${@:2}"; }
prepare_source() {
    local reference=$1 destination=$2 patch
    shift 2
    mkdir -p "$scratch/source"
    git -C "$reference" archive HEAD | tar -xf - -C "$scratch/source"
    (
        cd "$scratch/source"
        # The extracted source has its own patch paths, independent of the port worktree.
        export GIT_CEILING_DIRECTORIES="$scratch"
        for patch in "$@"; do
            run git apply --check "$ROOT/$patch"
            run git apply "$ROOT/$patch"
        done
    )
    "$XNU_PRELINK" config guard "$config" "$destination"
    rm -rf -- "${destination:?}"
    mkdir -p "$(dirname "$destination")"
    mv "$scratch/source" "$destination"
}
im4p_payload() {
    local src=$1 kind=$2
    local bytes offset field size count byte start tag
    # IM4P stores the payload before the optional compression metadata.
    bytes=($(head -c 512 "$src" | od -An -tu1))
    (( bytes[0] == 48 )) || { printf '无效的 IM4P 文件：%s\n' "$src" >&2; exit 1; }
    offset=2
    if (( bytes[1] & 128 )); then offset=$((2 + (bytes[1] & 127))); fi
    for ((field = 0; field < 4; field++)); do
        size=${bytes[offset + 1]}
        offset=$((offset + 2))
        if (( size & 128 )); then
            count=$((size & 127))
            size=0
            for ((byte = 0; byte < count; byte++)); do
                size=$(( (size << 8) | bytes[offset + byte] ))
            done
            offset=$((offset + count))
        fi
        start=$offset
        if (( field < 2 )); then
            tag=$(printf "$(printf '\\%03o' "${bytes[@]:start:size}")")
            if (( field == 0 )); then
                [[ $tag == IM4P ]] || { printf '无效的 IM4P 头：%s\n' "$src" >&2; exit 1; }
            else
                [[ $tag == "$kind" ]] || { printf 'IM4P 类型不匹配：%s\n' "$src" >&2; exit 1; }
            fi
        fi
        if (( field < 3 )); then offset=$((offset + size)); fi
    done
    { tail -c +$((start + 1)) "$src" || [[ $? -eq 141 ]]; } | head -c "$size"
}
prepare_ipsw() {
    local url digest downloads downloaded= device_class manifest count index identity= kernel_path trustcache_path os_path
    url=$(query /target_spec/ipsw/url raw)
    digest=$(query /target_spec/ipsw/sha256 raw)
    downloads=$(cd "$host_output/../.." && pwd)/downloads
    if [[ -z $ipsw ]]; then
        mkdir -p "$downloads"
        ipsw=$downloads/${url##*/}
        if [[ ! -f $ipsw ]]; then
            downloaded=$scratch/restore.ipsw
            run curl --fail --location --output "$downloaded" "$url"
            ipsw=$downloaded
        fi
    fi
    if [[ $(shasum -a 256 < "$ipsw" | awk '{print $1}') != "$digest" ]]; then
        printf 'IPSW SHA-256 不匹配：%s\n' "$ipsw" >&2
        exit 1
    fi
    if [[ -n $downloaded ]]; then
        ipsw=$downloads/${url##*/}
        mv "$downloaded" "$ipsw"
    fi

    device_class=$(query /target_spec/device/device_class raw)
    manifest=$scratch/BuildManifest.plist
    unzip -p "$ipsw" BuildManifest.plist > "$manifest"
    count=$(plutil -extract BuildIdentities raw "$manifest")
    for ((index = 0; index < count; index++)); do
        if [[ $(plutil -extract "BuildIdentities.$index.Info.DeviceClass" raw "$manifest") == "$device_class" &&
              $(plutil -extract "BuildIdentities.$index.Info.Variant" raw "$manifest") == "Customer Erase Install (IPSW)" ]]; then
            identity=$index
            break
        fi
    done
    [[ -n $identity ]] || { printf 'IPSW 中未找到对应的 BuildIdentity：%s\n' "$device_class" >&2; exit 1; }
    trustcache_path=$(plutil -extract "BuildIdentities.$identity.Manifest.StaticTrustCache.Info.Path" raw "$manifest")
    os_path=$(plutil -extract "BuildIdentities.$identity.Manifest.OS.Info.Path" raw "$manifest")
    if [[ $mode != package ]]; then
        kernel_path=$(plutil -extract "BuildIdentities.$identity.Manifest.KernelCache.Info.Path" raw "$manifest")
        unzip -p "$ipsw" "$kernel_path" > "$scratch/kernel.im4p"
        im4p_payload "$scratch/kernel.im4p" krnl > "$scratch/kernel.lzfse"
        mkdir -p "$(dirname "$kernelcache")"
        run compression_tool -decode -a lzfse -i "$scratch/kernel.lzfse" -o "$scratch/kernel.fat"
        run xcrun lipo "$scratch/kernel.fat" -thin "$(query /arch raw)" -output "$kernelcache"
    fi
    unzip -p "$ipsw" "$trustcache_path" > "$scratch/trustcache.im4p"
    # DarwinBoot expects a cache count and a byte offset for each cache.
    { printf '\001\000\000\000\010\000\000\000'; im4p_payload "$scratch/trustcache.im4p" trst; } > "$scratch/system.trustcache"
    unzip -p "$ipsw" "$os_path" > "$scratch/os.dmg"
}
disk_property() {
    diskutil info -plist "$1" | plutil -extract "$2" raw -
}

package_image() {
    local manifest_hash volume label
    manifest_hash=$(awk '/boot-manifest-hash = \[/ {active=1; next} active && /\];/ {exit} active {gsub(/[[:space:]]/, ""); printf "%s", toupper($0)}' "$(query /device_tree raw)")
    local image=$scratch/work.dmg size store container system cache userland gpu usb data preboot hardware nanobuddy disabled
    local images=$output/images
    size=$(query /target_spec/apfs_size raw)
    run hdiutil convert "$scratch/os.dmg" -format UDRW -o "$image"
    run hdiutil resize -size "$size" "$image"
    hdiutil attach -nomount -plist "$image" > "$scratch/disks.plist"
    image_disk=$(plutil -extract system-entities.0.dev-entry raw "$scratch/disks.plist")
    store=$(plutil -extract system-entities.1.dev-entry raw "$scratch/disks.plist")
    container=$(disk_property "$store" APFSContainerReference)
    run diskutil mount readOnly "${container}s1"
    system=$(disk_property "${container}s1" MountPoint)
    cache=$system/System/Library/Caches/com.apple.dyld/dyld_shared_cache_$(query /arch raw)
    userland=$(query /paths/platform_dir raw)/userland
    gpu=$output/userland/mali-metal
    usb=$output/userland/usb-console

    # Apple ships the shared cache extractor as a bundle with a blocks API.
    xcrun --sdk macosx clang -fblocks -x c - -o "$scratch/extract" <<'C'
#include <dlfcn.h>
#include <stdio.h>
typedef int (*Extractor)(const char *, const char *, void (^)(unsigned, unsigned));
int main(int argc, char **argv) {
    void *bundle = dlopen("/usr/lib/dsc_extractor.bundle", RTLD_NOW);
    Extractor extract = bundle ? dlsym(bundle, "dyld_shared_cache_extract_dylibs_progress") : NULL;
    if (!extract) {
        fprintf(stderr, "%s\n", dlerror());
        return 1;
    }
    return extract(argv[1], argv[2], ^(unsigned current, unsigned total) {});
}
C
    mkdir -p "$scratch/libraries"
    run "$scratch/extract" "$cache" "$scratch/libraries"
    run make -C "$userland/mali-metal" image-stage MESA_SOURCE="$output/userland/mesa" VENV="$output/userland/air2nir/venv" OUT="$gpu" PRELINK="$XNU_PRELINK" JOBS="$jobs" \
        XNU_SOURCE="$xnu_source" FRAMEWORKS="$scratch/libraries/System/Library/Frameworks" CACHE="$cache" \
        TRUSTCACHE="$scratch/system.trustcache" LAUNCHD_PLIST="$system/System/Library/xpc/launchd.plist"
    run make -C "$userland/usb-console" package OUT="$usb" PRELINK="$XNU_PRELINK" \
        IOKIT_FRAMEWORKS="$gpu/stubs/System/Library/Frameworks" TRUSTCACHE="$gpu/MaliMetal.trustcache" \
        LAUNCHD_PLIST="$gpu/root/System/Library/xpc/launchd.plist"
    run diskutil unmount "${container}s1"

    run sudo -v
    for volume in Data:D Preboot:B Update:E Hardware:H; do
        run diskutil apfs addVolume "$container" APFSX "${volume%:*}" -role "${volume#*:}" -nomount
    done
    for volume in 1 2 3 5; do
        run diskutil mount "${container}s$volume"
        run sudo diskutil enableOwnership "${container}s$volume"
    done
    system=$(disk_property "${container}s1" MountPoint)
    data=$(disk_property "${container}s2" MountPoint)
    preboot=$(disk_property "${container}s3" MountPoint)
    hardware=$(disk_property "${container}s5" MountPoint)
    run sudo ditto "$system/private/var" "$data"
    # Skip watchOS pairing setup and disable daemons that require Apple activation keys.
    nanobuddy=$data/mobile/Library/Preferences/com.apple.nanobuddy.plist
    disabled=$data/db/com.apple.xpc.launchd/disabled.plist
    run sudo mkdir -p "$(dirname "$nanobuddy")" "$(dirname "$disabled")"
    run sudo chown 501:501 "$(dirname "$nanobuddy")"
    run sudo chown 0:0 "$(dirname "$disabled")"
    run sudo chmod 755 "$(dirname "$disabled")"
    [[ -f $nanobuddy ]] || run sudo plutil -create binary1 "$nanobuddy"
    run sudo plutil -replace ForceNoBuddy -bool true "$nanobuddy"
    run sudo plutil -convert binary1 "$nanobuddy"
    run sudo chown 501:501 "$nanobuddy"
    run sudo chmod 644 "$nanobuddy"
    [[ -f $disabled ]] || run sudo plutil -create xml1 "$disabled"
    for label in 'com\.apple\.adid' 'com\.apple\.fairplayd\.G1' 'com\.apple\.identityservicesd'; do
        run sudo plutil -replace "$label" -bool true "$disabled"
    done
    run sudo plutil -convert xml1 "$disabled"
    run sudo chown 0:0 "$disabled"
    run sudo chmod 644 "$disabled"
    run sudo mkdir -p "$preboot/$manifest_hash/usr/standalone"
    run sudo ditto "$system/usr/standalone/firmware" "$preboot/$manifest_hash/usr/standalone/firmware"
    run sudo mkdir -p "$hardware/FactoryData/System/Library/Caches/com.apple.factorydata"
    run sudo ditto "$system/System/Library/Caches/com.apple.factorydata" "$hardware/FactoryData/System/Library/Caches/com.apple.factorydata"
    run sudo tar -xpf "$gpu/MaliMetal-stage.tar" -C "$system"
    run sudo tar -xpf "$usb/usb-console-root.tar" -C "$system"
    run codesign --verify --strict "$system/System/Library/Extensions/MaliMetal.bundle"
    run codesign --verify --strict "$system/usr/local/bin/usb-console"
    run codesign --verify --strict "$system/usr/local/bin/air2nir-gpu"
    run codesign --verify --strict --detached "$system/System/Library/xpc/launchd.plist.sig" "$system/System/Library/xpc/launchd.plist"
    run diskutil unmountDisk "$container"
    run /sbin/fsck_apfs -n "$store"
    mkdir -p "$images"
    cat "/dev/r${store#/dev/}" > "$scratch/watchos.apfs"
    run hdiutil detach "$image_disk"
    image_disk=
    mv "$scratch/watchos.apfs" "$images/watchos.apfs"
    cp "$usb/usb-console.trustcache" "$prelinked.trustcache"
}

kernelcache=$(query /paths/kernelcache raw)
prelinked=$(query /paths/prelinked_kernel raw)
xnu_source=$(query /paths/source raw)
jobs=${JOBS:-$(sysctl -n hw.ncpu)}
[[ $jobs =~ ^[1-9][0-9]*$ ]] || { printf '并行任务数必须是正整数：%s\n' "$jobs" >&2; exit 1; }
if ! query /target_spec keys | tr '\0' '\n' | grep -qx ipsw; then
    printf '构建目标未配置 IPSW：%s\n' "$version" >&2
    exit 1
fi
read_args "$XNU_PRELINK" config query "$config" /userland_sources keys
userland_sources=("${args[@]}")
if [[ $mode == package ]]; then
    [[ -f $prelinked && -d $xnu_source ]] || { printf '请先完成内核构建\n' >&2; exit 1; }
    sources=("${userland_sources[@]}")
else
    read_args "$XNU_PRELINK" config query "$config" /source_specs keys
    sources=("${args[@]}")
fi
for name in "${sources[@]}"; do
    reference=$(query /references/$name raw); commit=$(query /source_specs/$name/commit raw)
    if [[ ! -d $reference ]]; then
        run git init "$reference"
        run git -C "$reference" remote add origin "$(query /source_specs/$name/git raw)"
        command_for /source_specs/$name/sparse_paths
        sparse_paths=("${args[@]}"); fetch_options=()
        if ((${#sparse_paths[@]})); then
            fetch_options+=(--filter=blob:none)
            run git -C "$reference" sparse-checkout set -- "${sparse_paths[@]}"
        fi
        run git -C "$reference" fetch --depth 1 "${fetch_options[@]}" origin "$commit"
        run git -C "$reference" checkout --detach "$commit"
    fi
    revision=$(git -C "$reference" rev-parse HEAD)
    [[ $revision == "$commit" ]] || { printf '源码版本不匹配：%s\n' "$name" >&2; exit 1; }
done
if [[ $mode == build ]]; then
    command_for /patch_dir; directories=("${args[@]}"); patches=()
    for directory in "${directories[@]}"; do
        selected_patches=("$ROOT/$directory"/*.patch)
        ((${#selected_patches[@]})) || { printf '补丁目录为空：%s\n' "$directory" >&2; exit 1; }
        for patch in "${selected_patches[@]}"; do patches+=("${patch#"$ROOT/"}"); done
    done
    prepare_source "$(query /references/xnu raw)" "$(query /paths/source raw)" "${patches[@]}"
    length=$(query /provider count)
    for ((index=0; index<length; index++)); do
        name=$(query /provider/$index/reference raw); destination=$(query /provider/$index/source_work raw)
        command_for /provider/$index/patches
        prepare_source "$(query /references/$name raw)" "$destination" "${args[@]}"
    done
    adt=$(query /paths/adt raw)
    "$XNU_PRELINK" config guard "$config" "$adt"
    mkdir -p "$(dirname "$adt")"
    run "$host_output/xdtc" -I xdts -O adt -o "$adt" "$(query /device_tree raw)"
fi
for name in "${userland_sources[@]}"; do
    command_for "/userland_sources/$name"
    prepare_source "$(query /references/$name raw)" "$output/userland/$name" "${args[@]}"
done
length=$(query /host_build count)
for ((index=0; index<length; index++)); do
    command_for /host_build/$index
    run "${args[@]}"
done
prepare_ipsw
if [[ $mode == package ]]; then
    package_image
    printf '{"phase":"packaged"}\n'
    exit 0
fi
for tool in git make xcrun xcodebuild unifdef; do command -v "$tool" >&2; done
sdk_name=$(query /platform_sdk raw)
compiler_resource=$(xcrun --sdk "$sdk_name" clang -print-resource-dir)
profile_runtime=$(query /profile_runtime raw compiler_resource "$compiler_resource")
[[ -f $profile_runtime ]] || { printf '缺少 profile runtime：%s\n' "$profile_runtime" >&2; exit 1; }
platform_sdk=$(xcrun --sdk "$sdk_name" --show-sdk-path)
"$XNU_PRELINK" config set "$config" profile_runtime "$profile_runtime" platform_sdk "$platform_sdk" jobs "$jobs"
read_args "$XNU_PRELINK" config query "$config" /tool_sdks pairs
tool_sdks=("${args[@]}")
for ((index=0; index<${#tool_sdks[@]}; index+=2)); do
    sdk_path=$(xcrun --sdk "${tool_sdks[index+1]}" --show-sdk-path)
    "$XNU_PRELINK" config set "$config" "${tool_sdks[index]}" "$sdk_path"
done
read_args "$XNU_PRELINK" config query "$config" /environment pairs
for ((index=0; index<${#args[@]}; index+=2)); do export "${args[index]}=${args[index+1]}"; done
compile_source() {
    local record=$1 source=$2 object=$3 options=$4
    shift 4
    read_args "$XNU_PRELINK" config compile "$config" "$record" "$source" "$object" "$options" "$@"
    local directory
    directory=$("$XNU_PRELINK" config query "$record" /directory raw)
    (cd "$directory"; run env -u CPATH -u C_INCLUDE_PATH -u CPLUS_INCLUDE_PATH -u OBJC_INCLUDE_PATH "${args[@]}")
}
record=$(query /paths/compile_record raw)
if [[ $(query /ctf count) != 0 ]]; then
    ctf_source=$(query /ctf/source_work raw); name=$(query /ctf/reference raw)
    prepare_source "$(query /references/$name raw)" "$ctf_source"
    read_args "$XNU_PRELINK" config xcodebuild "$config" /ctf; (cd "$ctf_source"; run "${args[@]}")
    command_for /ctf/bins
    for executable in "${args[@]}"; do [[ -x $executable ]] || { printf '缺少 CTF 产物：%s\n' "$executable" >&2; exit 1; }; done
fi
command_for /prepare_dir; mkdir -p "${args[@]}"
length=$(query /header_copy count)
for ((index=0; index<length; index++)); do
    source=$(query /header_copy/$index/source raw); destination=$(query /header_copy/$index/dst raw)
    mkdir -p "$destination"
    read_args "$XNU_PRELINK" config query "$config" /header_copy/$index keys
    pattern=
    for key in "${args[@]}"; do [[ $key != pattern ]] || pattern=$(query /header_copy/$index/pattern raw); done
    if [[ -n $pattern ]]; then
        for header in "$source"/$pattern; do cp -p "$header" "$destination/"; done
    else cp -Rp "$source/." "$destination/"; fi
done
header_output=$(query /dispatch_header_output raw); mkdir -p "$header_output"
command_for /unifdef_options; unifdef_options=("${args[@]}")
for header in "$(query /dispatch_headers raw)"/*.h; do
    status=0
    unifdef "${unifdef_options[@]}" "$header" > "$header_output/${header##*/}" || status=$?
    ((status <= 1)) || exit "$status"
done
make_pairs() {
    local pointer=$1 key value pair_index
    read_args "$XNU_PRELINK" config query "$config" "$pointer" pairs
    for ((pair_index=0; pair_index<${#args[@]}; pair_index+=2)); do
        key=${args[pair_index]}; value=${args[pair_index+1]}; make_variables+=("$key=$value")
    done
}
make_variables=(); make_pairs /make
make_variables+=("RC_DARWIN_KERNEL_VERSION=$(query /target_spec/xnu/darwin raw)" "RC_ProjectSourceVersion=$(query /target_spec/xnu/version raw)" "MAKEJOBS=-j$jobs")
base_variables=("${make_variables[@]}")
make_pairs /headers_make
run make -C "$xnu_source" installhdrs "${make_variables[@]}"
firehose_archive=$(query /paths/firehose_archive raw)
if [[ ! -f $firehose_archive ]]; then
    destination=$(query /paths/firehose_source raw); name=$(query /firehose/reference raw)
    command_for /firehose/patches
    prepare_source "$(query /references/$name raw)" "$destination" "${args[@]}"
    "$XNU_PRELINK" config firehose "$config" "$destination/$(query /firehose/xcconfig raw)"
    read_args "$XNU_PRELINK" config xcodebuild "$config" /firehose; run "${args[@]}"
    [[ -f $firehose_archive ]] || { printf '缺少 Firehose 产物\n' >&2; exit 1; }
fi
make_variables=("${base_variables[@]}"); make_pairs /compile_options
make_command=(make -C "$xnu_source" "$(query /target raw)" "${make_variables[@]}")
make_variables=(); make_pairs /bootstrap_make
run "${make_command[@]}" "${make_variables[@]}"
for key in startup_record compile_record kernel_archive; do [[ -f $(query /paths/$key raw) ]] || { printf '缺少内核编译产物：%s\n' "$key" >&2; exit 1; }; done
command_for /kernel_symbol_inputs
xcrun nm -g -U -j "${args[@]}" | awk '/^_/ {print}' | LC_ALL=C sort -u > "$scratch/kernel-symbols"
archives=(); link_archives=(); length=$(query /provider count)
for ((index=0; index<length; index++)); do
    pointer=/provider/$index
    source_work=$(query "$pointer/source_work" raw); directory=$(query "$pointer/objects" raw); archive=$(query "$pointer/archive" raw); namespace=$(query "$pointer/namespace" raw)
    for path in "$directory" "$archive" "$namespace"; do "$XNU_PRELINK" config guard "$config" "$path"; done
    mkdir -p "$directory"
    provider_record=$(query "/paths/$(query "$pointer/record" raw)" raw)
    generated_count=$(query "$pointer/generate" count)
    for ((generated_index=0; generated_index<generated_count; generated_index++)); do
        command_for "$pointer/generate/$generated_index"
        run "${args[@]}"
    done
    command_for "$pointer/sources"; sources=("${args[@]}"); objects=()
    for ((source_index=0; source_index<${#sources[@]}; source_index++)); do
        source=$source_work/${sources[source_index]}; stem=${source##*/}; stem=${stem%.*}; printf -v object '%s/%04d-%s.o' "$directory" "$source_index" "$stem"
        compile_source "$provider_record" "$source" "$object" "$pointer"; objects+=("$object")
    done
    rm -f "$archive"; run xcrun ar rcs "$archive" "${objects[@]}"
    xcrun nm -g -U -j "$archive" | awk '/^_/ {print}' | LC_ALL=C sort -u > "$scratch/provider-symbols"
    LC_ALL=C comm -12 "$scratch/kernel-symbols" "$scratch/provider-symbols" > "$scratch/collisions"
    prefix=$(query "$pointer/namespace_prefix" raw)
    awk -v prefix="$prefix" '{if ($0 !~ /^_[a-zA-Z_][a-zA-Z0-9_]*$/) exit 1; name=substr($0,2); print "#define " name " " prefix name}' "$scratch/collisions" > "$namespace"
    if [[ -s $scratch/collisions ]]; then
        for ((source_index=0; source_index<${#sources[@]}; source_index++)); do
            read_args "$XNU_PRELINK" config compile "$config" "$provider_record" "$source_work/${sources[source_index]}" "${objects[source_index]}" "$pointer"
            (cd "$("$XNU_PRELINK" config query "$provider_record" /directory raw)"; run "${args[@]}" -include "$namespace")
        done
        rm -f "$archive"; run xcrun ar rcs "$archive" "${objects[@]}"
    fi
    xcrun nm -g -U -j "$archive" | awk '/^_/ {print}' | LC_ALL=C sort -u > "$scratch/provider-symbols"
    LC_ALL=C comm -12 "$scratch/kernel-symbols" "$scratch/provider-symbols" > "$scratch/collisions"
    [[ ! -s $scratch/collisions ]] || { cat "$scratch/collisions" >&2; exit 1; }
    cat "$scratch/kernel-symbols" "$scratch/provider-symbols" | LC_ALL=C sort -u > "$scratch/symbols"; mv "$scratch/symbols" "$scratch/kernel-symbols"
    archives+=("$archive")
    if [[ $(query "$pointer/force_load" raw) == true ]]; then link_archives+=("-Wl,-force_load,$archive"); else link_archives+=("$archive"); fi
done
length=$(query /driver count)
for ((index=0; index<length; index++)); do
    pointer=/driver/$index; name=$(query "$pointer/name" raw); directory=$(query "$pointer/output" raw); "$XNU_PRELINK" config guard "$config" "$directory"; mkdir -p "$directory"
    command_for "$pointer/sources"; sources=("${args[@]}"); objects=()
    for ((source_index=0; source_index<${#sources[@]}; source_index++)); do
        source=$ROOT/${sources[source_index]}; stem=${source##*/}; stem=${stem%.*}; object=$directory/$source_index-$stem.o
        compile_source "$record" "$source" "$object" "$pointer"; objects+=("$object")
    done
    archive=$directory/lib$name.a; rm -f "$archive"; run xcrun ar rcs "$archive" "${objects[@]}"
    archives+=("$archive"); link_archives+=("-Wl,-force_load,$archive")
done
command_for /link_options
link_options=("${args[@]}" "${link_archives[@]}"); quoted=
for option in "${link_options[@]}"; do printf -v escaped '%q' "$option"; quoted+=" $escaped"; done
command_for /link_deps
link_deps=("${archives[@]}" "${args[@]}"); dependencies=
for path in "${link_deps[@]}"; do dependencies+=" $path"; done
run "${make_command[@]}" "LD_KERNEL_ARCHIVES=${quoted# }" "XNU_EXTERNAL_KERNEL_ARCHIVES=${dependencies# }"
[[ -f $(query /paths/kernel raw) ]] || { printf '未生成目标内核\n' >&2; exit 1; }
linker=$(query /paths/kext_linker raw); mkdir -p "$(dirname "$linker")"
command_for /local_kexts/host_compile; run "${args[@]}"
base=$output/tools/kext-base.macho; state=$output/tools/kext-state.json
"$XNU_PRELINK" kext base "$config" "$base" "$state"
length=$(query /local_kext count)
for ((index=0; index<length; index++)); do
    pointer=/local_kext/$index
    directory=$(query "$pointer/output" raw); "$XNU_PRELINK" config guard "$config" "$directory"; mkdir -p "$directory"
    identifier=$("$XNU_PRELINK" kext metadata "$config" "$index")
    command_for "$pointer/sources"; sources=()
    for source in "${args[@]}"; do sources+=("$ROOT/$source"); done
    sources+=("$directory/kmod-info.c")
    command_for /local_kexts/runtime_sources
    for source in "${args[@]}"; do sources+=("$xnu_source/$source"); done
    objects=()
    for ((source_index=0; source_index<${#sources[@]}; source_index++)); do
        source=${sources[source_index]}; stem=${source##*/}; stem=${stem%.*}; object=$directory/$source_index-$stem.o
        if [[ $source == *.c ]]; then compile_source "$record" "$source" "$object" "$pointer" "$directory/kmod-runtime.h"
        else compile_source "$record" "$source" "$object" "$pointer"; fi
        objects+=("$object")
    done
    bundle=$directory/unlinked.macho
    command_for /local_kexts/bundle_link bundle "$bundle"; bundle_command=("${args[@]}")
    command_for "$pointer/link_options"; bundle_command+=("${args[@]}")
    run "${bundle_command[@]}" "${objects[@]}"
    "$XNU_PRELINK" kext layout "$config" "$index" "$base" "$state"
    read_args "$XNU_PRELINK" config query "$directory/layout.json" /arguments args
    run "${bundle_command[@]}" "${args[@]}" "${objects[@]}"
    "$XNU_PRELINK" kext imports "$config" "$index" "$base"
    read_args "$XNU_PRELINK" config query "$directory/layout.json" /addresses pairs
    addresses=("${args[@]}")
    command_for /local_kexts/link_order
    link_args=()
    for name in "${args[@]}"; do
        for ((address_index=0; address_index<${#addresses[@]}; address_index+=2)); do
            [[ ${addresses[address_index]} != "$name" ]] || link_args+=("${addresses[address_index+1]}")
        done
    done
    rm -f "$directory/linked.macho"
    "$linker" "$bundle" "$directory/dependency.macho" "$directory/linked.macho" "$identifier" "${link_args[@]}" > "$directory/link.json"
    "$XNU_PRELINK" kext finish "$config" "$index" "$state" "$directory/link.json"
done
kernel=$(query /paths/kernel raw)
manifests=(); length=$(query /local_kext count)
for ((index=0; index<length; index++)); do manifests+=("$(query /local_kext/$index/output raw)/prelink.json"); done
"$XNU_PRELINK" config guard "$config" "$prelinked"
mkdir -p "$(dirname "$prelinked")"
candidate_directory=$(mktemp -d "$(dirname "$prelinked")/.prelink.XXXXXX")
"$XNU_PRELINK" emit "$kernel" "$kernelcache" "$config" "$candidate_directory/kernel.macho" "${manifests[@]}"
mv "$candidate_directory/kernel.macho" "$prelinked"
package_image
