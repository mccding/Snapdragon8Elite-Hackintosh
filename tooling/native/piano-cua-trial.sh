#!/bin/bash
# SPDX-License-Identifier: MIT
# Compatibility launcher and A/B check for intact, signed Computer Use helpers.
# The file can also be distributed as piano-cua.command for Finder launch.
# --compat and --launch select the host's helper source for this invocation.
# No installer, sudo, automatic quit, permission changes or app modifications.
set -eu
set -o pipefail
umask 077
PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH LC_ALL=C
unset PERL5LIB PERLLIB PERL5OPT DITTONORSRC SYSTEM_VERSION_COMPAT
unset CODEX_HOME CODEX_ELECTRON_USER_DATA_PATH CODEX_SQLITE_HOME
unset CODEX_ELECTRON_COMPUTER_USE_APP_PATH CODEX_ELECTRON_SKIP_COMPUTER_USE_CANONICAL_REFRESH
unset CODEX_ELECTRON_RESOURCES_PATH SKY_CUA_SERVICE_PATH SKY_CUA_SERVICE_NATIVE_PIPE_PATH
unset SKY_CUA_NATIVE_PIPE SKY_CUA_NATIVE_PIPE_DIRECTORY

usage() {
    echo 'Usage: /bin/bash piano-cua-trial.sh --launch | --compat | --current | --trial | --prepare | --status'
    echo '--launch   核验并复用已部署的兼容助手。原配副本则由主程序切换。'
    echo '--compat   以 26.1218.102019 启动，重新部署已验证的 26.1204.1002225 助手。'
    echo '--prepare  仅为 --compat 和 --current 准备同一测试目录，方便配置 CC Switch。'
    echo '--trial    在独立目录下载、校验并启动官方旧版 26.1204.51411，仅供一次计算器测试。'
    echo '--current  在与 --compat 相同的测试目录中启动 26.1218.102019 和原配助手。'
    echo '--status   分别核实进程及独立目录中的两份签名文件，不启动程序。'
}

stop() {
    case "$1" in
        *-build-mismatch) echo '版本已变化，兼容启动已停止。请先检查原配版本。' >&2 ;;
        setup-required) echo '请先用 --compat 完成一次独立配置下的配对测试。' >&2 ;;
        deployment-changed) echo '准备期间助手副本发生变化，已停止。请用 --status 检查后再试。' >&2 ;;
        trial-required) echo '请保留已验证的旧版副本，或将原版 ZIP 放回下载目录后运行 --compat。' >&2 ;;
        *-signature|signature-control|gatekeeper) echo '未通过系统校验，已停止。请勿重签或跳过检查。' >&2 ;;
    esac
    printf 'stopped=%s\n' "$1" >&2
    exit 1
}

# Keep the regular script inert when run without arguments. Only the
# explicitly named Finder entry point selects the non-interactive mode.
if [ "$#" = 0 ] && [ "${0##*/}" = piano-cua.command ]; then set -- --launch; fi
[ "$#" = 1 ] || { usage; exit 2; }
quick=0
case "$1" in
    --launch) mode=compat; quick=1 ;;
    --trial) mode=trial ;;
    --current) mode=current ;;
    --compat) mode=compat ;;
    --prepare) mode=prepare ;;
    --status) mode=status ;;
    -h|--help) usage; exit 0 ;;
    *) usage; exit 2 ;;
esac
echo 'piano-cua-trial 5'
[ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ] || stop macos-arm64-required
[ "$UID" -ne 0 ] || stop run-as-normal-user
case "${HOME:-}" in /*) ;; *) stop invalid-home ;; esac

root="$HOME/Library/Application Support/Piano CUA Test"
filename=ChatGPT-darwin-arm64-26.1204.51411.zip
zip_sha=9e41b762c79b4bb5463e5bc7b75cce30099394cb444f41be8c1b98a447802f0e
service_path='Contents/Resources/cua_node/lib/node_modules/@oai/sky/Codex Computer Use.app'
client_path='Contents/SharedSupport/SkyComputerUseClient.app'
deployed="$root/current/codex/computer-use/Codex Computer Use.app"
trial_app="$root/trial/ChatGPT.app"

bounded() {
    perl -e 'alarm shift; exec @ARGV or exit 127' "$@"
}

# The CDHashes are from the arm64 CodeDirectories of the two complete
# distributions. Check identity as well as the selected build, including
# live copies deployed outside the main bundle.
identity() {
    case "$1" in
        host)
            identifier=com.openai.codex
            exe=ChatGPT
            older=2f22af1094abe4fba36953df37f05ef403b0c93e
            newer=8d6a64301938402d4fc8f3f850033bff8db12094 ;;
        service)
            identifier=com.openai.sky.CUAService
            exe=SkyComputerUseService
            older=5140f486e5260539b876725de1fcd55e87a97bd6
            newer=e9f7b8f609c50284a090d67b5fdc7de32b78e24d ;;
        client)
            identifier=com.openai.sky.CUAService.cli
            exe=SkyComputerUseClient
            older=094449ab98b6a735658cfe7fb9b4e0a1e54a8194
            newer=6918e2d9d18edc359ee1dd3736ba7a58f10ebefb ;;
    esac
    req="anchor apple generic and certificate leaf[subject.OU] = \"2DC432GLL2\" and identifier \"$identifier\""
}

check_controls() {
    local rc=0
    bounded 12 /usr/bin/codesign --verify -R="anchor apple" /usr/bin/codesign >/dev/null 2>&1 ||
        stop signature-control
    bounded 12 /usr/bin/codesign --verify -R="never" /usr/bin/codesign >/dev/null 2>&1 || rc=$?
    [ "$rc" = 3 ] || stop signature-control
}

classify() {
    local details hash path relative
    variant=unverified
    origin=unknown
    details=$(bounded 10 /usr/bin/codesign --display --verbose=4 "$1" 2>&1) || return 0
    hash=$(printf '%s\n' "$details" | awk '/^CDHash=/{sub(/^CDHash=/,""); print}')
    path=$(printf '%s\n' "$details" | awk '/^Executable=/{sub(/^Executable=/,""); print}')
    case "$hash" in
        "$older") variant=trial ;;
        "$newer") variant=current ;;
        *) variant=other ;;
    esac
    # A known CDHash at another role's path cannot establish provenance.
    if [ "$exe" = ChatGPT ]; then
        case "$path" in
            /Applications/ChatGPT.app/Contents/MacOS/ChatGPT|\
            "$HOME/Applications/ChatGPT.app/Contents/MacOS/ChatGPT") origin=installed ;;
            "$trial_app/Contents/MacOS/ChatGPT") origin=trial ;;
            /*) origin=external ;;
        esac
        return 0
    fi
    relative="Contents/MacOS/$exe"
    if [ "$exe" = SkyComputerUseClient ]; then relative="$client_path/$relative"; fi
    case "$path" in
        "$deployed/$relative") origin=deployed ;;
        "$HOME/.codex/computer-use/Codex Computer Use.app/$relative") origin=default ;;
        "/Applications/ChatGPT.app/$service_path/$relative"|\
        "$HOME/Applications/ChatGPT.app/$service_path/$relative") origin=embedded ;;
        "$trial_app/$service_path/$relative"|\
        "$root/trial/codex/computer-use/Codex Computer Use.app/$relative") origin=trial ;;
        /*) origin=external ;;
    esac
}

# Only read the command column. Never send signals, print paths or inspect
# the user's process arguments, environment, TCC records or login state.
snapshot() {
    local listing
    listing=$(bounded 5 /bin/ps -xww -U "$UID" -o pid=,comm= 2>/dev/null) || stop process-list
    processes=$(printf '%s\n' "$listing" |
        awk '$1 ~ /^[1-9][0-9]*$/ && NF >= 2 {
            rows++
            pid=$1
            sub(/^[[:space:]]*[0-9]+[[:space:]]+/, "")
            sub(/^.*\//, "")
            if ($0 ~ /^(ChatGPT|Codex|SkyComputerUseService|SkyComputerUseClient)$/)
                print pid, $0
        }
        END { if (!rows) exit 1 }') || stop process-list
}

require_quit() {
    snapshot
    if [ -n "$processes" ]; then
        echo '请先保存工作，完全退出 ChatGPT、Codex 及其 Computer Use 助手，再重试。' >&2
        stop still-running
    fi
}

report() {
    local role pid host=unknown service=unknown client=unknown pair=inconclusive
    local host_origin=unknown service_origin=unknown client_origin=unknown reason='host-mismatch'
    snapshot
    for role in host service client; do
        identity "$role"
        pid=$(printf '%s\n' "$processes" | awk -v exe="$exe" '
            $2 == exe {p=$1; n++}
            exe == "ChatGPT" && $2 == "Codex" {other=1}
            END {
                if (n > 1 || (n && other)) print "multiple"
                else if (n == 1) print p
            }')
        origin=unknown
        case "$pid" in
            '') variant=not-observed ;;
            multiple) variant=multiple ;;
            *)
                if bounded 12 /usr/bin/codesign --verify -R="$req" "$pid" >/dev/null 2>&1; then
                    classify "$pid"
                else
                    variant=unverified
                fi ;;
        esac
        printf 'live.%s=%s source=%s\n' "$role" "$variant" "$origin"
        case "$role" in
            host) host=$variant; host_origin=$origin ;;
            service) service=$variant; service_origin=$origin ;;
            client) client=$variant; client_origin=$origin ;;
        esac
    done
    # Inspect disk independently. A signed file cannot stand in for a live
    # process. Report the distinction even when another copy is running.
    inspect_deployment "$deployed"
    if [ "$host/$host_origin" = current/installed ]; then
        case "$service" in
            not-observed|multiple|unverified|other) reason="service-$service" ;;
            trial|current)
                if [ "$service_origin" != deployed ]; then
                    reason='service-source'
                elif [ "$client" != not-observed ] && [ "$client/$client_origin" != "$service/deployed" ]; then
                    reason='client-mismatch'
                elif [ "$disk_service/$disk_client" != "$service/$service" ]; then
                    reason='deployment-mismatch'
                else
                    if [ "$service" = trial ]; then pair=compat; else pair=current; fi
                fi ;;
        esac
    elif [ "$host/$host_origin" = trial/trial ] && [ "$service/$service_origin" = trial/trial ] &&
         { [ "$client" = not-observed ] || [ "$client/$client_origin" = trial/trial ]; }; then
        pair=trial
    fi
    if [ "$pair" != inconclusive ]; then
        reason=verified
        if [ "$mode" != status ] && [ "$pair" != "$mode" ]; then
            pair=inconclusive
            reason='unexpected-pair'
        fi
    fi
    printf 'pair=%s\n' "$pair"
    printf 'pair.reason=%s\n' "$reason"
    printf 'disk.service=%s disk.client=%s\n' "$disk_service" "$disk_client"
    if [ "$mode" != status ] && [ "$pair" = inconclusive ]; then
        echo '未确认运行组合。请保留 live.*、pair、pair.reason 和 disk.* 输出，不要修改系统权限。' >&2
    fi
}

# Validate the pinned deployed bundle, including nested code, before reuse.
# The short-lived client may already have exited. Its own release is required.
inspect_deployment() {
    local bundle=$1 part path base
    base=${bundle%/codex/computer-use/*}
    disk_service=unsafe
    disk_client=unsafe
    case "$base" in "$root/current"|"$root/trial") ;; *) return 0 ;; esac
    for path in "$root" "$base" "$base/codex" "$base/codex/computer-use" "$bundle"; do
        [ ! -L "$path" ] || return 0
        if [ ! -e "$path" ]; then disk_service=missing; disk_client=missing; return 0; fi
        [ -d "$path" ] && [ -O "$path" ] || return 0
    done
    [ ! -L "$bundle/Contents" ] && [ ! -L "$bundle/Contents/SharedSupport" ] || return 0
    for part in service client; do
        identity "$part"
        path=$bundle
        set -- --deep --strict
        if [ "$part" = client ]; then path="$bundle/$client_path"; set -- --strict; fi
        variant=unverified
        if [ -d "$path" ] && [ ! -L "$path" ] && [ ! -L "$path/Contents" ] &&
            [ ! -L "$path/Contents/MacOS" ] && [ -f "$path/Contents/MacOS/$exe" ] &&
            [ ! -L "$path/Contents/MacOS/$exe" ] &&
            bounded 45 /usr/bin/codesign --verify "$@" -R="$req" "$path" >/dev/null 2>&1; then
            classify "$path"
        fi
        if [ "$part" = service ]; then disk_service=$variant; else disk_client=$variant; fi
    done
}

check_controls
if [ "$mode" = status ]; then report; exit 0; fi
case "$(sysctl -n kern.osversion)/$(sysctl -n kern.osproductversion)" in
    26C5035r/27.3|26C5035r/27.3.0) ;;
    *) stop unexpected-system ;;
esac
if switch=$(sysctl -n kern.piano_cua_compat 2>/dev/null); then
    [ "$switch" = 0 ] || stop kernel-compat-active
fi
require_quit

# Only offer compatibility on the observed system. Use the same
# optional-symbol lookup and positive/negative controls as piano-cua-check.
# No trust calls, permission requests or writes to TCC.
if [ "$mode" = compat ]; then
    symbols=$(perl -T -MDynaLoader -e '
    use strict;
    alarm 6;
    my $root = "/System/Library/Frameworks/ApplicationServices.framework";
    my $h = DynaLoader::dl_load_file("$root/Versions/A/Frameworks/HIServices.framework/Versions/A/HIServices", 0)
         || DynaLoader::dl_load_file("$root/Frameworks/HIServices.framework/HIServices", 0)
         or exit 1;
    sub has { return DynaLoader::dl_find_symbol($h, $_[0]) ? 1 : 0 }
    exit 1 unless has("AXIsProcessTrusted") && has("AXIsProcessTrustedWithOptions")
        && has("kAXTrustedCheckOptionPrompt") && !has("piano_nonexistent_ax_control");
    print has("kAXTrustedCheckOptionTargetBundleIdentifier"),
          has("kAXTrustedCheckTargetAllApplications");
' 2>/dev/null) || symbols=unknown
    case "$symbols" in
        00) echo 'ax.environment=matches-beta1-gap' ;;
        01|10|11)
            echo '系统辅助功能接口已改变，请从「应用程序」使用原版。' >&2
            stop ax-environment-changed ;;
        *) stop ax-probe-inconclusive ;;
    esac
fi

# Reject symlinks and reused, non-private staging/profile directories.
private_dir() {
    if [ ! -e "$1" ] && [ ! -L "$1" ]; then
        if [ "$quick" = 1 ]; then stop setup-required; fi
        mkdir -m 700 "$1" || stop mkdir
    fi
    [ -d "$1" ] && [ -O "$1" ] && [ ! -L "$1" ] &&
        [ "$(stat -f '%Lp' "$1")" = 700 ] || stop unsafe-directory
}

prepare_trial() {
    local stage archive result
    if [ -e "$trial_app" ] || [ -L "$trial_app" ]; then return 0; fi
    # Never download or unpack anything from the Finder shortcut.
    if [ "$quick" = 1 ]; then stop trial-required; fi
    if [ "$mode" != trial ] &&
        { [ ! -f "$HOME/Downloads/$filename" ] || [ -L "$HOME/Downloads/$filename" ]; }; then
        stop trial-required
    fi
    stage=$(mktemp -d "$root/trial/stage.XXXXXXXX") || stop staging
    archive="$stage/$filename"
    if [ -f "$HOME/Downloads/$filename" ] && [ ! -L "$HOME/Downloads/$filename" ]; then
        echo '使用下载目录中已有的 ZIP，校验后才会解压。'
        bounded 180 /usr/bin/ditto --qtn "$HOME/Downloads/$filename" "$archive" 2>/dev/null ||
            stop local-copy
    elif [ "$mode" = trial ]; then
        echo '正在从 OpenAI 下载 665 MB 的官方旧版，仅用于兼容性测试。'
        /usr/bin/curl -q --proto '=https' --fail --show-error --progress-bar \
            --connect-timeout 20 --max-time 1200 --retry 2 --retry-max-time 1200 --output "$archive" \
            "https://persistent.oaistatic.com/codex-app-prod/$filename" || stop download
    else
        stop trial-required
    fi
    result=$(bounded 180 /usr/bin/shasum -a 256 < "$archive" 2>/dev/null) || stop checksum
    [ "${result%% *}" = "$zip_sha" ] || stop archive-mismatch
    echo 'archive.sha256=match'
    bounded 300 /usr/bin/ditto -x -k --qtn "$archive" "$stage/unpacked" 2>/dev/null ||
        stop extract
    [ -d "$stage/unpacked/ChatGPT.app" ] && [ ! -L "$stage/unpacked/ChatGPT.app" ] ||
        stop archive-layout
    [ ! -e "$trial_app" ] && [ ! -L "$trial_app" ] || stop already-exists
    mv -n "$stage/unpacked/ChatGPT.app" "$trial_app" || stop stage-app
    # Only discard this run's private copy of the verified archive.
    rm -f "$archive"
    rmdir "$stage/unpacked" "$stage" 2>/dev/null || :
}

verify_bundle() {
    local role=$1 path=$2 expected=$3
    identity "$role"
    [ -d "$path" ] && [ ! -L "$path" ] && [ ! -L "$path/Contents" ] &&
        [ ! -L "$path/Contents/MacOS" ] && [ -f "$path/Contents/MacOS/$exe" ] &&
        [ ! -L "$path/Contents/MacOS/$exe" ] || stop "$role-bundle"
    if [ "$role" = host ]; then
        bounded 180 /usr/bin/codesign --verify --deep --strict -R="$req" "$path" >/dev/null 2>&1 ||
            stop host-signature
    else
        bounded 45 /usr/bin/codesign --verify --strict -R="$req" "$path" >/dev/null 2>&1 ||
            stop "$role-signature"
    fi
    classify "$path"
    [ "$variant" = "$expected" ] || stop "$role-build-mismatch"
    printf '%s.signature=match build=%s\n' "$role" "$variant"
}

verify_release() {
    local bundle=$1 release=$2
    verify_bundle host "$bundle" "$release"
    verify_bundle service "$bundle/$service_path" "$release"
    verify_bundle client "$bundle/$service_path/$client_path" "$release"
    bounded 120 /usr/sbin/spctl --assess --type execute "$bundle" >/dev/null 2>&1 ||
        stop gatekeeper
    echo "gatekeeper=accepted build=$release"
}

# Let the app do its normal signed-helper deployment into this profile.
# Refuse a redirected or unrelated existing destination before a refresh.
check_destination() {
    local dir="$profile/codex/computer-use" item
    for item in "$dir" "$dir/Codex Computer Use.app" "$profile/electron/computer-use-helper.receipt"; do
        [ ! -L "$item" ] || stop unsafe-destination
        if [ -e "$item" ]; then [ -O "$item" ] || stop unsafe-destination; fi
    done
    if [ -e "$dir" ]; then [ -d "$dir" ] || stop unsafe-destination; fi
    if [ "$quick" = 1 ] && [ ! -d "$dir/Codex Computer Use.app" ]; then
        stop setup-required
    fi
    stored_release=missing
    if [ -e "$dir/Codex Computer Use.app" ]; then
        inspect_deployment "$dir/Codex Computer Use.app"
        case "$disk_service/$disk_client" in
            trial/trial|current/current) stored_release=$disk_service ;;
            *) stop unknown-destination ;;
        esac
    fi
}

# Hold the host, Codex home and Electron settings constant for the A/B test.
# Never let the newer host migrate the old test profile or the user's home.
private_dir "$root"
if [ "$mode" = trial ]; then profile="$root/trial"; else profile="$root/current"; fi
private_dir "$profile"
private_dir "$profile/codex"
private_dir "$profile/electron"
check_destination
if [ -s "$profile/codex/config.toml" ] && [ -f "$profile/codex/config.toml" ]; then
    echo 'profile.config=present'
else
    echo 'profile.config=missing-or-empty'
fi
if [ "$mode" = prepare ]; then
    echo 'profile=ready'
    echo 'CC Switch 的 Codex 配置目录可选择以下位置，设置后请保存。'
    echo '目录为 ~/Library/Application Support/Piano CUA Test/current/codex'
    exit 0
fi
case "$mode" in
    trial)
        host=trial
        host_version=26.1204.51411
        helper_version=26.1204.1002225
        app=$trial_app
        prepare_trial ;;
    current|compat)
        host=current
        host_version=26.1218.102019
        helper_version=26.1222.1002638
        app=/Applications/ChatGPT.app
        if [ ! -d "$app" ]; then app="$HOME/Applications/ChatGPT.app"; fi
        if [ "$mode" = compat ]; then
            helper_version=26.1204.1002225
            private_dir "$root/trial"
            prepare_trial
        fi ;;
esac
printf 'test=%s host=%s helper=%s\n' "$mode" "$host_version" "$helper_version"
echo '正在校验应用、助手签名及 macOS 运行许可。'
verify_release "$app" "$host"

# Only the compatibility modes pass a source. The host deploys the complete
# service bundle (including its own client) to CODEX_HOME/computer-use.
# This host refreshes an explicit source on every process start. On a
# shortcut restart only, retain an already verified copy of the same build.
# --compat remains the explicit refresh path. Never redirect the IPC endpoint.
deployment=bundled
set -- -n --env "CODEX_HOME=$profile/codex" \
    --env "CODEX_ELECTRON_USER_DATA_PATH=$profile/electron"
if [ "$mode" = compat ]; then
    verify_release "$trial_app" trial
    set -- "$@" --env "CODEX_ELECTRON_COMPUTER_USE_APP_PATH=$trial_app/$service_path"
    deployment=refresh
    if [ "$quick" = 1 ] && [ "$stored_release" = trial ]; then
        # Full host assessment can take time. Check the destination again
        # before asking this process to leave the signed files in place.
        inspect_deployment "$deployed"
        [ "$disk_service/$disk_client" = trial/trial ] || stop deployment-changed
        set -- "$@" --env CODEX_ELECTRON_SKIP_COMPUTER_USE_CANONICAL_REFRESH=1
        deployment=reuse
    fi
fi
if [ "$quick" = 1 ]; then
    echo '即将使用旧版助手，可能缺少安全更新。请关闭敏感窗口，仅短时使用。'
fi
require_quit
printf 'deployment=%s\n' "$deployment"
bounded 30 /usr/bin/open "$@" "$app" --args "--user-data-dir=$profile/electron" \
    >/dev/null 2>&1 || stop launch
echo 'launch=requested'
if [ "$quick" = 1 ]; then
    echo '已请求启动兼容组合，沿用原测试配置。需要核对实际助手时，在发出操作请求后运行 --status。'
    exit 0
fi
echo '请关闭敏感窗口，仅短时测试计算器。系统权限、钥匙串和部分数据仍可能共享。'
echo '不要安装更新、变更授权或让助手操作其他应用。'
if [ "$mode" = compat ]; then
    echo '请在发出计算器测试请求后按回车，核对新版主程序和旧助手是否配对。'
else
    echo '请在发出计算器测试请求后按回车，核对实际运行的版本。'
fi
echo '也可以在另一个终端用 --status 复查。'
if IFS= read -r _; then report; fi
