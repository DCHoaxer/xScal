#!/usr/bin/env bash
# Builds dxgi.dll into dist. XSCAL_FH4=OFF keeps the exception tables clang writes.
# --sign puts a Certum signature on dist/dxgi.dll. Log in to SimplySign Desktop first.
set -euo pipefail

project_dir=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
cd "${project_dir}"

# started from the file manager
if [[ ! -t 0 && ! -t 1 && -n ${KDE_FULL_SESSION:-} && ${XSCAL_BUILD_IN_TERMINAL:-0} != 1 ]] &&
        command -v kitty >/dev/null; then
    exec kitty --hold env XSCAL_BUILD_IN_TERMINAL=1 bash "${project_dir}/build.sh" "$@"
fi

fail() {
    echo "Error: $*" >&2
    exit 1
}

build_tests=OFF
sign_dxgi=OFF
for option in "$@"; do
    case "${option}" in
        --tests) build_tests=ON ;;
        --sign) sign_dxgi=ON ;;
        *) fail "usage: ./build.sh [--tests] [--sign]" ;;
    esac
done

fh4=${XSCAL_FH4:-ON}
[[ ${fh4} == ON || ${fh4} == OFF ]] || fail "XSCAL_FH4 must be ON or OFF"

has_local_files=OFF
[[ -f cmake/local.cmake ]] && has_local_files=ON
[[ ${build_tests} == OFF || ${has_local_files} == ON ]] || fail "the tests are not in this checkout"

build_dir="${project_dir}/build/fedora-xwin"
dev_build_dir="${build_dir}-dev"
dist_dir="${project_dir}/dist"
database_dir="${build_dir}/Data/XSCAL/AddressLibrary"
plugins_dir="${build_dir}/MinSizeRel/Data/XSCAL/Plugins"
sign_tool="${build_dir}/xscal-sign.exe"
xwin_root=${XWIN_ROOT:-"${HOME}/.xwin"}
sdk_include_dir=${XSCAL_SDK_INCLUDE_DIR:-"${project_dir}/sdk/include"}
yyjson_dir=${XSCAL_YYJSON_DIR:-"${project_dir}/third_party/yyjson"}
libdeflate_dir=${XSCAL_LIBDEFLATE_DIR:-"${project_dir}/third_party/libdeflate"}
signing_key=${XSCAL_SIGNING_KEY:-"${HOME}/xscal-signing/project.key"}
signing_certificate=${XSCAL_SIGNING_CERTIFICATE:-"${HOME}/xscal-signing/project.xcert"}
# signing certificate followed by the Certum intermediate
certum_chain=${XSCAL_CERTUM_CHAIN:-"${HOME}/xscal-signing/certum.pem"}
certum_module=${XSCAL_CERTUM_MODULE:-/usr/lib64/libSimplySignPKCS.so}
export XSCAL_ADDRESS_LIBRARY_KEY_FILE=${XSCAL_ADDRESS_LIBRARY_KEY_FILE:-"${HOME}/xscal-signing/address_library.key"}
export WINEPREFIX=${XSCAL_WINEPREFIX:-"${build_dir}/wine"}
export WINEDEBUG=-all

[[ -f ${sdk_include_dir}/xscal/plugin_api.h ]] ||
    fail "set XSCAL_SDK_INCLUDE_DIR to the directory containing xscal/plugin_api.h"
[[ -f ${yyjson_dir}/yyjson.c ]] || fail "set XSCAL_YYJSON_DIR to the directory containing yyjson.c"
[[ -f ${libdeflate_dir}/lib/deflate_decompress.c ]] ||
    fail "set XSCAL_LIBDEFLATE_DIR to the libdeflate 1.22 source directory"

programs=(cmake ninja clang-cl lld-link llvm-lib llvm-ml llvm-mt llvm-rc llvm-readobj python3)
[[ ${has_local_files} == OFF ]] || programs+=(wine64 wineboot winepath)
for program in "${programs[@]}"; do
    command -v "${program}" >/dev/null || fail "${program} is not installed"
done

if [[ ${sign_dxgi} == ON ]]; then
    for program in osslsigncode pkcs11-tool; do
        command -v "${program}" >/dev/null || fail "${program} is not installed"
    done
    for file in "${certum_chain}" "${certum_module}"; do
        [[ -f ${file} ]] || fail "${file} is missing"
    done
    certum_slots=$(pkcs11-tool --module "${certum_module}" -L 2>&1) || true
    grep -Fq 'Code Signing' <<< "${certum_slots}" || fail "log in to SimplySign Desktop first"
fi

if [[ ! -d ${xwin_root}/crt/include || ! -d ${xwin_root}/sdk/include ]]; then
    [[ -z ${XWIN_ROOT:-} ]] || fail "XWIN_ROOT has no xwin SDK: ${xwin_root}"
    command -v xwin >/dev/null || fail "xwin is not installed (cargo install xwin --locked)"
    echo "Downloading the Windows SDK..."
    xwin --accept-license --cache-dir "${HOME}/.xwin-cache" \
        --sdk-version 10.0.26100 --crt-version 14.44.17.14 --arch x86_64 --variant desktop \
        splat --output "${xwin_root}"
fi

configure_options=(
    -G Ninja
    -DCMAKE_BUILD_TYPE=MinSizeRel
    -DCMAKE_TOOLCHAIN_FILE="${project_dir}/cmake/toolchains/xwin-clang.cmake"
    -DXWIN_ROOT="${xwin_root}"
    -DXSCAL_SDK_INCLUDE_DIR="${sdk_include_dir}"
    -DXSCAL_YYJSON_DIR="${yyjson_dir}"
    -DXSCAL_LIBDEFLATE_DIR="${libdeflate_dir}"
    -DXSCAL_FH4="${fh4}"
)
build_targets=(dxgi)

if [[ ${has_local_files} == ON ]]; then
    for file in "${signing_key}" "${signing_certificate}" "${XSCAL_ADDRESS_LIBRARY_KEY_FILE}"; do
        [[ -f ${file} ]] || fail "${file} is missing"
    done
    python3 -I tools/api_docs/build_api_docs.py --check
    mkdir -p "${WINEPREFIX}"
    [[ -f ${WINEPREFIX}/system.reg ]] || wineboot -u

    configure_options+=(
        -DCMAKE_PROJECT_xscal_INCLUDE="${project_dir}/cmake/local.cmake"
        -DFALLOUT76_DLSS_FRAME_GEN_WINEPREFIX="${WINEPREFIX}"
        -DXSCAL_ADDRESS_LIBRARY_KEY_FILE="${XSCAL_ADDRESS_LIBRARY_KEY_FILE}"
        -DXSCAL_SIGNING_KEY="${signing_key}"
        -DXSCAL_SIGNING_CERTIFICATE="${signing_certificate}"
        -DXSCAL_SIGNING_WINEPREFIX="${WINEPREFIX}"
        -DXSCAL_BUILD_TESTS="${build_tests}"
        -DXSCAL_BUILD_PLUGIN_TESTS=OFF
        -DXSCAL_BUILD_DLSS_FRAME_GEN_PLUGIN=ON
        -DFALLOUT76_DLSS_FRAME_GEN_ENABLE_DIAGNOSTICS="${XSCAL_DLSS_FRAME_GEN_DIAGNOSTICS:-0}"
        -DFALLOUT76_DLSS_FRAME_GEN_ENABLE_CAPTURE=OFF
        -DXSCAL_BUILD_FAVORITES_VISIBLE_PLUGIN=OFF
        -DXSCAL_BUILD_SKIP_ANYTHING_PLUGIN=ON
        -DXSCAL_BUILD_MOVIE_API_TEST_PLUGIN=ON
    )
    build_targets+=(
        xscal_sign
        xscal_skip_anything_plugin
        xscal_dlss_frame_gen_plugin
        xscal_movie_api_test_plugin
        example_plugin
    )
    if [[ ${build_tests} == ON ]]; then
        build_targets+=(xscal_tests fallout76_skip_anything_tests plugin_sdk_tests)
    fi
    if [[ ${fh4} == ON ]]; then
        build_targets+=(exception_cases_fh3 exception_cases_fh4)
    fi
fi

echo "Building..."
cmake -S . -B "${build_dir}" "${configure_options[@]}"
cmake --build "${build_dir}" --clean-first --target "${build_targets[@]}"
if [[ ${has_local_files} == ON ]]; then
    # only for the SDK zip
    echo "Building the development dxgi.dll..."
    cmake -S . -B "${dev_build_dir}" "${configure_options[@]}" -DXSCAL_DEV_BUILD=ON
    cmake --build "${dev_build_dir}" --clean-first --target dxgi
fi

echo "Checking dxgi.dll..."
# <dll> <llvm-readobj option> <text>...
require_in_dll() {
    local dll=$1 output text
    output=$(llvm-readobj "$2" "${dll}")
    for text in "${@:3}"; do
        grep -Fq "${text}" <<< "${output}" || fail "${dll##*/} has no ${text}"
    done
}
# <dll> <import name pattern>
refuse_import() {
    local output
    output=$(llvm-readobj --coff-imports "$1")
    if grep -Eiq "Name: ($2)" <<< "${output}"; then
        fail "${1##*/} imports $2"
    fi
}
list_exports() {
    llvm-readobj --coff-exports "$1" | awk '/Ordinal:/ { ordinal = $2 } /Name:/ { print ordinal ":" $2 }' | xargs
}
dll="${build_dir}/dxgi.dll"
mingw_runtime='(libgcc|libstdc\+\+|libwinpthread).*\.dll'
require_in_dll "${dll}" --file-headers IMAGE_FILE_MACHINE_AMD64 IMAGE_FILE_DLL \
    IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA \
    IMAGE_DLL_CHARACTERISTICS_NX_COMPAT
require_in_dll "${dll}" --coff-load-config 'LoadConfig ['
require_in_dll "${dll}" --coff-tls-directory 'TLSDirectory {'
require_in_dll "${dll}" --unwind 'RuntimeFunction {'
refuse_import "${dll}" "${mingw_runtime}|DXGI\.dll|Sleep( |$)"
# the game imports some of these by ordinal
[[ $(list_exports "${dll}") == "1:ApplyCompatResolutionQuirking 2:CompatString 3:CompatValue \
4:DXGIDumpJournal 5:PIXBeginCapture 6:PIXEndCapture 7:PIXGetCaptureState \
8:SetAppCompatStringPointer 9:UpdateHMDEmulationStatus 10:CreateDXGIFactory \
11:CreateDXGIFactory1 12:CreateDXGIFactory2 13:DXGID3D10CreateDevice \
14:DXGID3D10CreateLayeredDevice 15:DXGID3D10GetLayeredDeviceSize 16:DXGID3D10RegisterLayers \
17:DXGIDeclareAdapterRemovalSupport 18:DXGIDisableVBlankVirtualization \
19:DXGIGetDebugInterface1 20:DXGIReportAdapterConfiguration" ]] ||
    fail "dxgi.dll exports do not match src/dxgi_proxy.def"
[[ ${fh4} == OFF ]] || python3 -B cmake/fh4/check.py "${dll}"

copy_dxgi_to_dist() {
    local output="${dist_dir}/dxgi.dll"
    if [[ ${sign_dxgi} == OFF ]]; then
        cp "${dll}" "${output}"
        echo "dist/dxgi.dll has no Certum signature. Use --sign for a public zip."
        return
    fi
    # osslsigncode does not overwrite files
    rm -f "${output}"
    PKCS11_PROVIDER_MODULE="${certum_module}" \
        osslsigncode sign -provider /usr/lib64/ossl-modules/pkcs11.so \
        -key 'pkcs11:token=Code%20Signing;type=private' -certs "${certum_chain}" -h sha256 \
        -n xScal -ts http://time.certum.pl -in "${dll}" -out "${output}" < /dev/null ||
        fail "could not sign dxgi.dll"
    osslsigncode verify -in "${output}" > "${build_dir}/certum_verify.txt" 2>&1 ||
        fail "dxgi.dll has no valid Certum signature, see ${build_dir}/certum_verify.txt"
}

if [[ ${has_local_files} == OFF ]]; then
    mkdir -p "${dist_dir}"
    copy_dxgi_to_dist
    echo "Built dxgi.dll ($(stat --format=%s "${dll}") bytes) in ${dist_dir}."
    exit
fi

echo "Checking the plugins..."
frame_gen_dll="${plugins_dir}/Fallout76_DLSSFrameGen.dll"
require_in_dll "${frame_gen_dll}" --file-headers IMAGE_FILE_MACHINE_AMD64 IMAGE_FILE_DLL
refuse_import "${frame_gen_dll}" "${mingw_runtime}"
[[ $(list_exports "${frame_gen_dll}") == '1:XScalFramegen_OutputFrames 2:XScalPlugin_Query' ]] ||
    fail "Fallout76_DLSSFrameGen.dll has the wrong exports"

if [[ ${fh4} == ON ]]; then
    echo "Comparing FH3 and FH4 exceptions..."
    python3 -B cmake/fh4/check.py "${dev_build_dir}/dxgi.dll"
    for format in fh3 fh4; do
        wine64 "${build_dir}/exception_cases_${format}.exe" > "${build_dir}/exception_cases_${format}.txt" ||
            fail "exception_cases_${format}.exe failed"
    done
    diff "${build_dir}"/exception_cases_{fh3,fh4}.txt || fail "FH4 exceptions differ from FH3"
fi

if [[ ${build_tests} == ON ]]; then
    echo "Running the tests..."
    python3 -B tools/address_tool/test_address_data.py
    wine64 "${build_dir}/xscal_tests.exe"
    wine64 "${build_dir}/plugins/fallout76_skip_anything/tests/fallout76_skip_anything_tests.exe"
    wine64 "${build_dir}/Rtests/plugin_sdk/MinSizeRel/plugin_sdk_tests.exe"
fi

echo "Filling dist..."
verify() {
    wine64 "${sign_tool}" "$1" "$(winepath -w "$2")" || fail "${2##*/} has no valid signature"
}
dist_databases="${dist_dir}/Data/XSCAL/AddressLibrary"
dist_plugins="${dist_dir}/Data/XSCAL/Plugins"
mkdir -p "${database_dir}" "${dist_databases}" "${dist_plugins}"
rm -f "${database_dir}"/version-*.bin "${dist_databases}"/version-*.bin
python3 -B tools/address_tool/address_tool.py build "${database_dir}"
for database in "${database_dir}"/version-*.bin; do
    wine64 "${sign_tool}" sign-database --key "$(winepath -w "${signing_key}")" \
        --certificate "$(winepath -w "${signing_certificate}")" "$(winepath -w "${database}")"
    cp "${database}" "${dist_databases}"
    verify verify-database "${dist_databases}/${database##*/}"
done

copy_dxgi_to_dist
cp xscal.ini "${dist_dir}"
cp third_party/libdeflate/COPYING "${dist_dir}/libdeflate.COPYING.txt"
cp "${plugins_dir}"/Fallout76_SkipAnything.dll{,.sig} "${dist_plugins}"
verify verify "${dist_plugins}/Fallout76_SkipAnything.dll"
cp "${plugins_dir}"/{Fallout76_SkipAnything.README.md,SkipAnything.json,imgui.LICENSE.txt} "${dist_plugins}"
verify verify "${frame_gen_dll}"
cp "${plugins_dir}/Framegen.Pack2" "${dist_dir}"

sdk_stage="${build_dir}/sdk-package"
rm -rf "${sdk_stage}" "${dist_dir}/xScal-SDK.zip"
mkdir -p "${sdk_stage}/sdk/bin/dev"
cp -r sdk/{include,cmake,template} sdk/guide.html "${sdk_stage}/sdk"
mkdir -p "${sdk_stage}/sdk/cmake/toolchains"
cp cmake/toolchains/xwin-clang.cmake "${sdk_stage}/sdk/cmake/toolchains"
cp "${sign_tool}" "${sdk_stage}/sdk/bin"
cp "${dev_build_dir}/dxgi.dll" "${sdk_stage}/sdk/bin/dev"
(cd "${sdk_stage}" && cmake -E tar cf "${dist_dir}/xScal-SDK.zip" --format=zip sdk)

echo "Built dxgi.dll ($(stat --format=%s "${dll}") bytes), the databases, plugins and xScal-SDK.zip in ${dist_dir}."
