#!/bin/bash
# SPDX-License-Identifier: MIT
# Read-only macOS diagnostic for Computer Use on piano. No AX calls, TCC
# queries, app launches, settings changes, or unfiltered logs.
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
export PATH LC_ALL=C
unset PERL5LIB PERLLIB PERL5OPT SYSTEM_VERSION_COMPAT

usage() {
    echo 'Usage: /bin/bash piano-cua-check.sh [--app PATH.app] [--live] [--logs]'
    echo 'Use --app for ChatGPT.app, Codex.app or the nested Computer Use app.'
    echo 'Use --live to check running helpers and piano display/Metal indicators.'
    echo 'Use --logs to count selected helper events in the last 5 minutes.'
}

app=
logs=0
live=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --app)
            if [ "$#" -lt 2 ] || [ ! -d "$2/Contents" ]; then
                echo 'Expected an existing .app bundle.' >&2
                exit 2
            fi
            app=${2%/}
            shift 2 ;;
        --live) live=1; shift ;;
        --logs) logs=1; shift ;;
        --help|-h) usage; exit 0 ;;
        *) usage >&2; exit 2 ;;
    esac
done
if [ "$(uname -s)" != Darwin ]; then
    echo 'Run this check in Terminal on the macOS tablet.' >&2
    exit 2
fi

# Limit reports to short version tokens. Never print file paths, process
# arguments, certificate details, or raw log messages.
version() {
    local v
    v=$("$@" 2>/dev/null) || v=
    case "$v" in
        ''|*[!0-9A-Za-z._+-]*) printf 'unknown' ;;
        *) printf '%.48s' "$v" ;;
    esac
}

echo 'piano-cua-check 3'
build=$(version sysctl -n kern.osversion)
product=$(version sysctl -n kern.osproductversion)
printf 'os.build=%s os.product=%s sw.build=%s sw.product=%s\n' \
    "$build" "$product" "$(version sw_vers -buildVersion)" "$(version sw_vers -productVersion)"
for name in compat service_reads; do
    v=$(version sysctl -n "kern.piano_cua_$name")
    printf 'kern.piano_cua_%s=%s\n' "$name" "$v"
done

# Bash 3.2 built without job control can ignore pipefail. Append a final
# status line even on timeout so a filter can reject partial input without
# storing raw logs in a variable or on disk.
query() {
    local rc=0
    perl -e 'alarm shift; exec @ARGV or exit 127' "$@" || rc=$?
    printf '\npiano-query-status=%d\n' "$rc"
}

# Use the same signals as tools/live-regression-probe.sh. A display mode
# alone does not identify the installed graphics stack or boot image.
if [ "$live" = 1 ]; then
    refresh=$(set -o pipefail
        query 4 /usr/sbin/ioreg -rc PianoDpu 2>/dev/null |
            awk '{ complete = ($0 == "piano-query-status=0") }
                 /"piano-dpu-refresh-hz" = (60|120|144)$/ { hz = $NF }
                 END { if (!complete) exit 1; if (hz) print hz }'
    ) || refresh=
    ws=$(version sysctl -n machdep.piano_gpu_v2_ws)
    case "$ws" in 0|1) ;; *) ws=unknown ;; esac
    v2=not-found
    if [ -d /Library/GPUBundles/NativeAdrenoMetalV2.bundle ]; then v2=present; fi
    printf 'piano.refresh_hz=%s gpu_v2_ws=%s metal_v2_bundle=%s\n' "${refresh:-unknown}" "$ws" "$v2"
fi

# Use dyld, even when HIServices only exists in the shared cache. A missing
# positive control or a Perl/dlopen failure makes the probe inconclusive.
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
    00|01|10|11)
        printf 'ax.controls=ok ax.target_bundle=%s ax.all_applications=%s\n' \
            "${symbols%?}" "${symbols#?}" ;;
    *) echo 'ax.controls=unknown ax.target_bundle=unknown ax.all_applications=unknown' ;;
esac
case "$build/$product/$symbols" in
    26C5035r/27.3/00|26C5035r/27.3.0/00) echo 'ax.environment=matches-beta1-gap' ;;
    */*/unknown|unknown/*|*/unknown/*) echo 'ax.environment=inconclusive' ;;
    *) echo 'ax.environment=other' ;;
esac

bundle_info() {
    local plist="$1/Contents/Info.plist"
    printf '%s.version=%s build=%s\n' "$2" \
        "$(version plutil -extract CFBundleShortVersionString raw -o - "$plist")" \
        "$(version plutil -extract CFBundleVersion raw -o - "$plist")"
}

# Keep codesign text private, including app paths and unrelated identities.
# codesign(1) SPECIFYING REQUIREMENTS: -R takes a file unless the expression
# starts with '='. Exit 3 denotes a valid signature failing the requirement.
check_code() {
    local rc reason
    if { code_text=$(perl -e 'alarm 8; exec @ARGV or exit 127' /usr/bin/codesign "$@" 2>&1); } 2>/dev/null; then
        code_result=ok
        return
    else
        rc=$?
    fi
    case "$rc" in
        2) reason=arguments ;;
        3) reason='requirement-mismatch' ;;
        126|127) reason=tool-unavailable ;;
        142) reason=timeout ;;
        *)
            case "$code_text" in
                *"not signed at all"*) reason=unsigned ;;
                *"sealed resource"*|*"unsealed content"*|*"resource envelope"*|*"resource fork"*)
                    reason=resources ;;
                *"certificate"*|*"CSSMERR_TP_"*|*"chain to self-signed root"*) reason=certificate ;;
                *"invalid signature"*|*"code or signature modified"*) reason=integrity ;;
                *"No such process"*) reason=exited ;;
                *"No such file or directory"*) reason=missing-file ;;
                *"Operation not permitted"*|*"Permission denied"*) reason=access ;;
                *"syntax error"*|*"invalid requirement"*) reason=syntax ;;
                *) reason=failed ;;
            esac ;;
    esac
    code_result="$reason($rc)"
}

# A positive and a negative control catch a broken tool or an ignored -R.
check_code --verify -R="anchor apple" /usr/bin/codesign
positive=$code_result
check_code --verify -R="never" /usr/bin/codesign
negative=$code_result
if [ "$positive/$negative" = 'ok/requirement-mismatch(3)' ]; then
    controls=ok
    echo 'codesign.controls=ok'
else
    controls=inconclusive
    printf 'codesign.controls=inconclusive codesign.apple=%s codesign.never=%s\n' "$positive" "$negative"
fi

# Classify only the two signed service builds in the paired test.
# Never print unknown hashes. This cannot establish authorization.
service_build() {
    local hash
    hash=$(printf '%s\n' "$code_text" | awk '/^CDHash=/{sub(/^CDHash=/,""); print}')
    case "$hash" in
        e9f7b8f609c50284a090d67b5fdc7de32b78e24d) printf 'target' ;;
        5140f486e5260539b876725de1fcd55e87a97bd6) printf 'trial' ;;
        ''|*[!0-9a-f]*) printf 'unknown' ;;
        *) if [ "${#hash}" = 40 ]; then printf 'other'; else printf 'unknown'; fi ;;
    esac
}

# Only exact names from the current user's command column. Do not request
# arguments or environment. An absent short-lived client is inconclusive.
live_info() {
    local binary=$1 role=$2 exe=$3 req=$4 pid path source=unknown build_id=unknown
    if ! pid=$(set -o pipefail
        query 4 /bin/ps -xww -U "$UID" -o pid=,comm= 2>/dev/null |
            awk -v exe="$exe" '
                { complete = ($0 == "piano-query-status=0") }
                $1 ~ /^[1-9][0-9]*$/ {
                    p = $1
                    sub(/^[[:space:]]*[0-9]+[[:space:]]+/, "")
                    sub(/^.*\//, "")
                    if ($0 == exe) { count++; pid = p }
                }
                END {
                    if (!complete) exit 1
                    if (count == 1) print pid; else if (count > 1) print "multiple"
                }'
    ); then
        printf '%s.live=unavailable\n' "$role"
        return
    fi
    case "$pid" in
        '') printf '%s.live=not-observed\n' "$role"; return ;;
        multiple) printf '%s.live=multiple\n' "$role"; return ;;
    esac
    check_code --display --verbose=4 "$pid"
    if [ "$code_result" = ok ]; then
        if [ "$role" = service ]; then build_id=$(service_build); fi
        path=$(printf '%s\n' "$code_text" | awk '/^Executable=/{sub(/^Executable=/, ""); print; exit}')
        case "$path" in
            /*)
                if [ "$path" -ef "$binary" ]; then
                    source=same-file
                elif [ -f "$path" ]; then
                    source=other-file
                fi ;;
        esac
    fi
    check_code --verify -R="$req" "$pid"
    printf '%s.live=%s source=%s' "$role" "$code_result" "$source"
    if [ "$role" = service ]; then
        if [ "$controls/$code_result" != ok/ok ]; then build_id=unknown; fi
        printf ' build_id=%s' "$build_id"
    fi
    printf '\n'
}

signature_info() {
    local bundle=$1 role=$2 exe=$3 ident=$4 req display fields basic strict requirement state build_id=unknown
    req="anchor apple generic and certificate leaf[subject.OU] = \"2DC432GLL2\" and identifier \"$ident\""
    if [ "$live" = 1 ]; then
        live_info "$bundle/Contents/MacOS/$exe" "$role" "$exe" "$req"
    fi
    check_code --display --verbose=4 "$bundle"
    display=$code_result
    fields='identifier=unknown team=unknown adhoc=unknown'
    if [ "$display" = ok ]; then
        if [ "$role" = service ]; then build_id=$(service_build); fi
        fields=$(printf '%s\n' "$code_text" | awk -v expected="$ident" '
            BEGIN { id = team = adhoc = "unknown" }
            /^Identifier=/ { id = ($0 == "Identifier=" expected ? "match" : "other") }
            /^TeamIdentifier=/ { team = ($0 == "TeamIdentifier=2DC432GLL2" ? "match" : "other") }
            /^TeamIdentifier=(not set)?$/ { team = "missing" }
            /^CodeDirectory .*flags=/ { if (adhoc != "yes") adhoc = index($0, "adhoc") ? "yes" : "no" }
            /^Signature=adhoc$/ { adhoc = "yes" }
            END { printf "identifier=%s team=%s adhoc=%s", id, team, adhoc }')
    fi
    printf '%s.display=%s %s\n' "$role" "$display" "$fields"
    check_code --verify "$bundle"
    basic=$code_result
    check_code --verify --strict "$bundle"
    strict=$code_result
    check_code --verify -R="$req" "$bundle"
    requirement=$code_result
    state=unverified
    if [ "$basic/$strict/$requirement" = ok/ok/ok ] &&
       [ "$fields" = 'identifier=match team=match adhoc=no' ] &&
       [ "$controls" = ok ]; then
        state=match
    fi
    printf '%s.signature=%s basic=%s strict=%s requirement=%s\n' \
        "$role" "$state" "$basic" "$strict" "$requirement"
    if [ "$role" = service ]; then
        if [ "$state" != match ]; then build_id=unknown; fi
        printf 'service.build_id=%s\n' "$build_id"
    fi
}

helper_info() {
    local bundle=$1 role=$2 exe=$3 ident=$4
    if [ ! -f "$bundle/Contents/MacOS/$exe" ]; then
        printf '%s.bundle=not-found\n' "$role"
        return
    fi
    bundle_info "$bundle" "$role"
    if [ "$(version plutil -extract CFBundleExecutable raw -o - "$bundle/Contents/Info.plist")" != "$exe" ]; then
        printf '%s.signature=unexpected-executable\n' "$role"
        return
    fi
    signature_info "$bundle" "$role" "$exe" "$ident"
    if [ "$role" = service ]; then
        # Scan only the expected file as data. Literal names establish
        # neither authenticity nor the runtime branch taken.
        local refs
        refs=$(perl -e '
            use strict;
            alarm 5;
            exit 1 if -l $ARGV[0];
            open my $fh, "<:raw", $ARGV[0] or exit 1;
            my $remaining = -s $fh;
            exit 1 unless -f $fh && $remaining && $remaining <= 128 * 1024 * 1024;
            my ($prev, $bundle, $all) = ("", 0, 0);
            while ($remaining > 0) {
                my $n = read $fh, my $chunk, ($remaining < 65536 ? $remaining : 65536);
                exit 1 unless $n;
                $remaining -= $n;
                my $s = $prev . $chunk;
                $bundle ||= index($s, "kAXTrustedCheckOptionTargetBundleIdentifier") >= 0;
                $all ||= index($s, "kAXTrustedCheckTargetAllApplications") >= 0;
                last if $bundle && $all;
                $prev = length($s) > 64 ? substr($s, -64) : $s;
            }
            print $bundle && $all ? "both" : ($bundle || $all ? "one" : "none");
        ' "$bundle/Contents/MacOS/$exe" 2>/dev/null) || refs=unknown
        printf 'service.ax_option_names=%s\n' "$refs"
    fi
}

inspect() {
    local root=$1 label=$2 service base
    printf 'app=%s\n' "$label"
    if [ -f "$root/Contents/MacOS/SkyComputerUseService" ]; then
        service=$root
    else
        bundle_info "$root" host
        base="$root/Contents/Resources/cua_node/lib/node_modules/@oai/sky"
        service="$base/Codex Computer Use.app"
        if [ ! -d "$service" ]; then
            service="$base/ChatGPT Computer Use.app"
        fi
        if [ ! -d "$service" ]; then
            echo 'service.bundle=not-found'
            return
        fi
    fi
    helper_info "$service" service SkyComputerUseService com.openai.sky.CUAService
    helper_info "$service/Contents/SharedSupport/SkyComputerUseClient.app" \
        client SkyComputerUseClient com.openai.sky.CUAService.cli
}

if [ -n "$app" ]; then
    case "$app" in /*) ;; *) app="$PWD/$app" ;; esac
    inspect "$app" specified
else
    found=0
    for dir in /Applications "$HOME/Applications"; do
        for label in ChatGPT Codex 'Codex Computer Use' 'ChatGPT Computer Use'; do
            if [ -d "$dir/$label.app/Contents" ]; then
                found=1
                inspect "$dir/$label.app" "$label"
            fi
        done
    done
    [ "$found" = 1 ] || echo 'app=not-found (use --app PATH.app)'
fi

if [ "$logs" = 1 ]; then
    # Only emit counters when the bounded log query completed successfully.
    set -o pipefail
    counts=$(query 12 /usr/bin/log show \
        --last 5m --info --debug --style compact \
        --predicate 'process == "SkyComputerUseService" OR process == "SkyComputerUseClient"' \
        2>/dev/null | awk '
        { complete = ($0 == "piano-query-status=0") }
        /Created screenshot status=0([^0-9]|$)/ {shot++}
        /Skyshot/ && /com[.]apple[.]systempreferences/ {settings++}
        /invalidated because the client process/ {invalid++}
        /Failed to configure Codex Computer Use Statsig/ {statsig++}
        /Computer Use permissions are still pending|(^|[^0-9])-10014([^0-9]|$)/ {pending++}
        /Computer Use permissions are not granted|(^|[^0-9])-10009([^0-9]|$)/ {denied++}
        /Broken pipe/ {broken++}
        END {
            if (!complete) exit 1
            printf "logs.5m screenshot_ok=%d settings_skyshot=%d xpc_invalidated=%d statsig_failed=%d",
                shot, settings, invalid, statsig
            printf " pending=%d not_granted=%d broken_pipe=%d", pending, denied, broken}') || counts='logs.5m=unavailable'
    printf '%s\n' "$counts"
fi
