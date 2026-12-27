#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
[[ ${GITHUB_ACTIONS:-} == true ]] || { echo 'Use GitHub Actions for this build.' >&2; exit 1; }
mkdir -p work/logs dist

fetch() {
    local repo=$1 rev=$2 dir=$3
    shift 3
    echo "$repo $rev" | tee "work/logs/$dir.source"
    mkdir "work/$dir"
    curl --fail --location --silent --show-error "https://codeload.github.com/$repo/tar.gz/$rev" |
        tar -xz --strip-components=1 -C "work/$dir" "$@"
}

linux=87b69755cfd30f028f8f8822a7f1ea88036f7d88
rely=1b4fa2becee3acde1ced164293f6d996e70af3ce
fetch lky005/ruby-linux-mainline c4abe046619f238a47881d6231868e16dc4f7228 ruby
fetch Ac1d1x/pissarro-kernel c15a740ad948bb86dacdbc10ae5d02835bb1e06a pissarro
fetch Rely-xcy/android_kernel_xiaomi_pissarro_rely "$rely" rely --wildcards \
    "android_kernel_xiaomi_pissarro_rely-$rely/arch/arm64/boot/dts/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/include/*" \
    "android_kernel_xiaomi_pissarro_rely-$rely/arch/arm64/configs/pissarro_defconfig" &
vendor_pid=$!
fetch torvalds/linux "$linux" linux
wait "$vendor_pid"
cat work/logs/*.source > dist/sources
# Keep git apply rooted at the extracted kernel, not the enclosing port repository.
git -C work/linux init -q
printf '%s\n' "port $GITHUB_SHA" 'android/kernel/common 2b61eb911346e930d0453e4b405b52f6c17df1f1' >> dist/sources

apply_patch() {
    local file=$1
    shift
    echo "Applying ${file#"$PWD"/} $*"
    git -C work/linux apply --exclude='arch/arm64/boot/dts/*' "$@" "$file"
}

# Never use a board DTS or the complete series from another handset.
shopt -s nullglob
for component in mt6877 android touch display; do
    dir="$PWD/port/$component"
    if [[ -e $dir/series ]]; then
        while read -r source number filter; do
            case "$source" in
                ''|'#'*) continue ;;
                ruby) patches=work/ruby/patches/base ;;
                pissarro) patches=work/pissarro/patches ;;
                *) echo "Unknown patch source: $source" >&2; exit 1 ;;
            esac
            files=("$PWD/$patches/$number"-*.patch)
            [[ ${#files[@]} == 1 ]] || { echo "Ambiguous or missing patch $source $number" >&2; exit 1; }
            apply_patch "${files[0]}" ${filter:+"--include=$filter"}
        done < "$dir/series"
    fi
    for patch in "$dir"/*.patch; do apply_patch "$patch"; done
    if [[ -d $dir/linux ]]; then cp -a "$dir/linux/." work/linux/; fi
done
