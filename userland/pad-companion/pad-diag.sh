#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# 一加平板 Pro（OPD2404 / OPD2403）免 sudo 只读全链路硬件诊断脚本（POSIX sh 兼容）。
# 仅读取非特权内核 sysctl 与用户态偏好，不修改任何系统状态、不采集账户或 Wi-Fi 凭据。

set -eu

SYSCTL_BIN="${PAD_DIAG_SYSCTL_BIN:-sysctl}"
DEFAULTS_BIN="${PAD_DIAG_DEFAULTS_BIN:-defaults}"
IOREG_BIN="${PAD_DIAG_IOREG_BIN:-ioreg}"
PMSET_BIN="${PAD_DIAG_PMSET_BIN:-pmset}"
JSON_MODE=0
CHECK_MODE=0

print_usage() {
    printf '%s\n' \
        "Usage: pad-diag.sh [--json|--check] [-h|--help]" \
        "" \
        "Read-only hardware diagnostics for OnePlus Pad Pro (OPD2404 / OPD2403)." \
        "  --json    Output full telemetry as a single-line JSON object" \
        "  --check   Print concise subsystem readiness summary" \
        "Requires no sudo and collects no credentials."
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --json)
            JSON_MODE=1
            ;;
        --check)
            CHECK_MODE=1
            ;;
        -h|--help)
            print_usage
            exit 0
            ;;
        *)
            printf 'pad-diag: unknown option: %s\n' "$1" >&2
            print_usage >&2
            exit 2
            ;;
    esac
    shift
done

if [ "$JSON_MODE" -eq 1 ] && [ "$CHECK_MODE" -eq 1 ]; then
    printf 'pad-diag: --json and --check are mutually exclusive\n' >&2
    exit 2
fi

read_sysctl() {
    key="$1"
    val=$("$SYSCTL_BIN" -n "$key" 2>/dev/null || true)
    # 折叠多行为单行空格分隔并去除首尾空白
    printf '%s' "$val" | tr '\r\n' '  ' | sed 's/^[[:space:]]*//; s/[[:space:]]*$//'
}

read_default() {
    domain="$1"
    key="$2"
    val=$("$DEFAULTS_BIN" read "$domain" "$key" 2>/dev/null || true)
    printf '%s' "$val" | tr '\r\n' '  ' | sed 's/^[[:space:]]*//; s/[[:space:]]*$//'
}

read_powerd_default() {
    key="$1"
    val=$("$DEFAULTS_BIN" -currentHost read /Library/Preferences/org.opd2404.powerd "$key" 2>/dev/null || true)
    val=$(printf '%s' "$val" | tr '\r\n' '  ' | sed 's/^[[:space:]]*//; s/[[:space:]]*$//')
    if [ -n "$val" ]; then
        printf '%s' "$val"
        return 0
    fi
    if [ -n "$PLATFORM_UUID" ]; then
        set -- "/Library/Preferences/ByHost/org.opd2404.powerd.$PLATFORM_UUID.plist"
    else
        set -- /Library/Preferences/ByHost/org.opd2404.powerd.*.plist
    fi
    for bh in "$@"; do
        [ -f "$bh" ] || continue
        bh_domain=${bh%.plist}
        val=$(read_default "$bh_domain" "$key")
        if [ -n "$val" ]; then
            printf '%s' "$val"
            return 0
        fi
    done
    read_default "/Library/Preferences/org.opd2404.powerd" "$key"
}

read_companion_default() {
    key="$1"
    val=$(read_default "pad-companion" "$key")
    if [ -n "$val" ]; then
        printf '%s' "$val"
        return 0
    fi
    read_default "org.opd2404.companion" "$key"
}

json_escape() {
    printf '%sX' "$1" | LC_ALL=C awk '
        BEGIN {
            for (i = 1; i < 32; i++) {
                ord[sprintf("%c", i)] = i
            }
            raw = ""
            first = 1
        }
        {
            if (!first) raw = raw "\n"
            first = 0
            raw = raw $0
        }
        END {
            s = substr(raw, 1, length(raw) - 1)
            n = length(s)
            for (i = 1; i <= n; i++) {
                c = substr(s, i, 1)
                if (c == "\\") printf "\\\\"
                else if (c == "\"") printf "\\\""
                else if (c in ord) printf "\\u%04x", ord[c]
                else printf "%s", c
            }
        }
    '
}

AWK_PRIVACY_FUNCS='
function init_ctrl(    i) {
    for (i = 1; i < 32; i++) ctrl_ch[sprintf("%c", i)] = 1
    ctrl_ch[sprintf("%c", 127)] = 1
}
function strip_ctrl(s,    i, n, c, out) {
    out = ""
    n = length(s)
    for (i = 1; i <= n; i++) {
        c = substr(s, i, 1)
        out = out ((c in ctrl_ch) ? " " : c)
    }
    return out
}
function is_alnum(c) { return c ~ /^[0-9A-Za-z]$/ }
function is_hex(c)   { return c ~ /^[0-9A-Fa-f]$/ }
function redact_uuids(s,    out, rest, pre, tok, prev, nxt, pat) {
    pat = "[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]"
    out = ""
    rest = s
    while (match(rest, pat)) {
        pre = substr(rest, 1, RSTART - 1)
        tok = substr(rest, RSTART, RLENGTH)
        prev = (RSTART > 1) ? substr(rest, RSTART - 1, 1) : ((length(out) > 0) ? substr(out, length(out), 1) : "")
        nxt = substr(rest, RSTART + RLENGTH, 1)
        if ((prev == "" || !is_alnum(prev)) && (nxt == "" || !is_alnum(nxt))) {
            out = out pre "<uuid>"
            rest = substr(rest, RSTART + RLENGTH)
        } else {
            out = out pre substr(tok, 1, 1)
            rest = substr(rest, RSTART + 1)
        }
    }
    return out rest
}
function redact_macs(s,    out, rest, pre, tok, prev, nxt, nxt2, sep, pat) {
    pat = "[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]:[0-9A-Fa-f][0-9A-Fa-f]|[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]-[0-9A-Fa-f][0-9A-Fa-f]"
    out = ""
    rest = s
    while (match(rest, pat)) {
        pre = substr(rest, 1, RSTART - 1)
        tok = substr(rest, RSTART, RLENGTH)
        sep = substr(tok, 3, 1)
        prev = (RSTART > 1) ? substr(rest, RSTART - 1, 1) : ((length(out) > 0) ? substr(out, length(out), 1) : "")
        nxt = substr(rest, RSTART + RLENGTH, 1)
        nxt2 = substr(rest, RSTART + RLENGTH + 1, 1)
        if ((prev == "" || !is_alnum(prev)) && (nxt == "" || (!is_alnum(nxt) && !(nxt == sep && is_hex(nxt2))))) {
            out = out pre "<mac>"
            rest = substr(rest, RSTART + RLENGTH)
        } else {
            out = out pre substr(tok, 1, 1)
            rest = substr(rest, RSTART + 1)
        }
    }
    return out rest
}
function valid_ipv6_tok(tok,    core, pct, n, parts, i, colons, dcol, hexes) {
    pct = index(tok, "%")
    core = (pct > 0) ? substr(tok, 1, pct - 1) : tok
    if (index(core, ":::") > 0) return 0
    if (core ~ /[^0-9A-Fa-f:]/) return 0
    dcol = 0
    colons = 0
    hexes = 0
    for (i = 1; i <= length(core); i++) {
        if (substr(core, i, 1) == ":") {
            colons++
            if (i > 1 && substr(core, i - 1, 1) == ":") dcol++
        } else {
            hexes++
        }
    }
    if (dcol > 1 || hexes == 0) return 0
    if (dcol == 0 && (colons < 3 || substr(core, 1, 1) == ":" || substr(core, length(core), 1) == ":")) return 0
    n = split(core, parts, ":")
    for (i = 1; i <= n; i++) {
        if (length(parts[i]) > 4) return 0
    }
    return 1
}
function redact_ipv6(s,    out, rest, pre, tok, prev, prev2, nxt, pat, tail) {
    pat = "([0-9A-Fa-f]+(:[0-9A-Fa-f]+)*::[0-9A-Fa-f:]*|::[0-9A-Fa-f][0-9A-Fa-f:]*|[0-9A-Fa-f]+:[0-9A-Fa-f]+:[0-9A-Fa-f]+:[0-9A-Fa-f:]+)(%[A-Za-z0-9._-]+)?"
    out = ""
    rest = s
    while (match(rest, pat)) {
        pre = substr(rest, 1, RSTART - 1)
        tok = substr(rest, RSTART, RLENGTH)
        tail = out pre
        prev = (length(tail) >= 1) ? substr(tail, length(tail), 1) : ""
        prev2 = (length(tail) >= 2) ? substr(tail, length(tail) - 1, 1) : ""
        nxt = substr(rest, RSTART + RLENGTH, 1)
        if ((prev == "" || (!is_alnum(prev) && !(prev == ":" && (is_hex(prev2) || prev2 == ":")))) &&
            (nxt == "" || (!is_alnum(nxt) && nxt != ":")) &&
            valid_ipv6_tok(tok)) {
            out = tail "<ip>"
            rest = substr(rest, RSTART + RLENGTH)
        } else {
            out = tail substr(tok, 1, 1)
            rest = substr(rest, RSTART + 1)
        }
    }
    return out rest
}
function redact_ipv4(s,    out, rest, pre, tok, prev, nxt, pat, octs, ok, i) {
    pat = "[0-9][0-9]?[0-9]?\\.[0-9][0-9]?[0-9]?\\.[0-9][0-9]?[0-9]?\\.[0-9][0-9]?[0-9]?"
    out = ""
    rest = s
    while (match(rest, pat)) {
        pre = substr(rest, 1, RSTART - 1)
        tok = substr(rest, RSTART, RLENGTH)
        prev = (RSTART > 1) ? substr(rest, RSTART - 1, 1) : ((length(out) > 0) ? substr(out, length(out), 1) : "")
        nxt = substr(rest, RSTART + RLENGTH, 1)
        ok = 1
        if ((prev != "" && (is_alnum(prev) || prev == ".")) || (nxt != "" && (is_alnum(nxt) || nxt == "."))) {
            ok = 0
        } else {
            split(tok, octs, ".")
            for (i = 1; i <= 4; i++) {
                if ((octs[i] + 0) > 255) ok = 0
            }
        }
        if (ok) {
            out = out pre "<ip>"
            rest = substr(rest, RSTART + RLENGTH)
        } else {
            out = out pre substr(tok, 1, 1)
            rest = substr(rest, RSTART + 1)
        }
    }
    return out rest
}
function redact_user_paths(s,    out, rest, pre, tok, prev, pat) {
    pat = "/[Uu][Ss][Ee][Rr][Ss]/[^] \t\r\n\"\047;,)}><]+"
    out = ""
    rest = s
    while (match(rest, pat)) {
        pre = substr(rest, 1, RSTART - 1)
        tok = substr(rest, RSTART, RLENGTH)
        prev = (RSTART > 1) ? substr(rest, RSTART - 1, 1) : ((length(out) > 0) ? substr(out, length(out), 1) : "")
        if (prev == "" || !is_alnum(prev)) {
            out = out pre "/Users/<redacted>"
            rest = substr(rest, RSTART + RLENGTH)
        } else {
            out = out pre substr(tok, 1, 1)
            rest = substr(rest, RSTART + 1)
        }
    }
    return out rest
}
function redact_serials(s,    out, rest, pre, tok, prev, pat) {
    pat = "([Ss][Ee][Rr][Ii][Aa][Ll]([Nn][Uu][Mm][Bb][Ee][Rr])?|[Ss]/[Nn]|[Ss][Nn])(=|:[ ]*)[A-Za-z0-9._-]+"
    out = ""
    rest = s
    while (match(rest, pat)) {
        pre = substr(rest, 1, RSTART - 1)
        tok = substr(rest, RSTART, RLENGTH)
        prev = (RSTART > 1) ? substr(rest, RSTART - 1, 1) : ((length(out) > 0) ? substr(out, length(out), 1) : "")
        if (prev == "" || (!is_alnum(prev) && prev != "_" && prev != "/")) {
            out = out pre "serial=<redacted>"
            rest = substr(rest, RSTART + RLENGTH)
        } else {
            out = out pre substr(tok, 1, 1)
            rest = substr(rest, RSTART + 1)
        }
    }
    return out rest
}
function redact_emails(s,    out, rest, pre, tok, prev, nxt, pat) {
    pat = "[A-Za-z0-9._%+-]+@[A-Za-z0-9-]+(\\.[A-Za-z0-9-]+)*\\.[A-Za-z][A-Za-z]+"
    out = ""
    rest = s
    while (match(rest, pat)) {
        pre = substr(rest, 1, RSTART - 1)
        tok = substr(rest, RSTART, RLENGTH)
        prev = (RSTART > 1) ? substr(rest, RSTART - 1, 1) : ((length(out) > 0) ? substr(out, length(out), 1) : "")
        nxt = substr(rest, RSTART + RLENGTH, 1)
        if ((prev == "" || prev !~ /^[A-Za-z0-9._%+-]$/) && (nxt == "" || nxt !~ /^[A-Za-z0-9.@]$/)) {
            out = out pre "<email>"
            rest = substr(rest, RSTART + RLENGTH)
        } else {
            out = out pre substr(tok, 1, 1)
            rest = substr(rest, RSTART + 1)
        }
    }
    return out rest
}
function sanitize_privacy(s) {
    s = strip_ctrl(s)
    s = redact_uuids(s)
    s = redact_macs(s)
    s = redact_ipv6(s)
    s = redact_ipv4(s)
    s = redact_user_paths(s)
    s = redact_serials(s)
    s = redact_emails(s)
    gsub(/[ \t]+/, " ", s)
    sub(/^ /, "", s)
    sub(/ $/, "", s)
    return s
}
'

sanitize_diag_text() {
    printf '%sX' "$1" | LC_ALL=C awk "$AWK_PRIVACY_FUNCS"'
        BEGIN { init_ctrl(); raw = ""; first = 1 }
        {
            if (!first) raw = raw " "
            first = 0
            raw = raw $0
        }
        END {
            s = substr(raw, 1, length(raw) - 1)
            printf "%s", sanitize_privacy(s)
        }
    '
}

extract_sleep_counters() {
    printf '%s\n' "$1" | LC_ALL=C awk '
        BEGIN {
            keys[1] = "will_sleep="
            keys[2] = "has_woken="
            keys[3] = "prep="
            keys[4] = "hall_wakes="
            keys[5] = "pwr_wakes="
            keys[6] = "chg_wakes="
            keys[7] = "usb_wakes="
            keys[8] = "spur_hall="
            keys[9] = "spur_usb="
            keys[10] = "usb_glitch="
            keys[11] = "clamshell="
            keys[12] = "entries="
            keys[13] = "asleep_ms="
            keys[14] = "spurious="
            keys[15] = "cpu_off_fail="
            keys[16] = "deep=("
            keys[17] = "aosd("
            keys[18] = "cxsd("
            keys[19] = "ready="
            keys[20] = "veto="
            nkeys = 20
        }
        {
            for (i = 1; i <= NF; i++) {
                tok = $i
                for (k = 1; k <= nkeys; k++) {
                    pref = keys[k]
                    if (index(tok, pref) == 1 && !(k in found)) {
                        found[k] = tok
                        break
                    }
                }
            }
        }
        END {
            out = ""
            for (k = 1; k <= nkeys; k++) {
                if (k in found) {
                    out = (out == "" ? found[k] : out " " found[k])
                }
            }
            if (out != "") printf "%s", out
        }
    '
}

parse_pmset_assertions() {
    printf '%s\n' "$1" | LC_ALL=C awk "$AWK_PRIVACY_FUNCS"'
        BEGIN {
            init_ctrl()
            order[1] = "PreventUserIdleSystemSleep"
            order[2] = "PreventSystemSleep"
            order[3] = "NoIdleSleepAssertion"
            order[4] = "ExternalMedia"
            order[5] = "PreventUserIdleDisplaySleep"
            order[6] = "NoDisplaySleepAssertion"
            norder = 6
            for (i = 1; i <= norder; i++) blocking[order[i]] = 1
            saw_syswide = 0
            blocker_count = 0
            max_show = 8
            kernel_str = "unavailable"
            prev_str = "unavailable"
            has_pending = 0
            pending_base = ""
            pending_for_pid = ""
        }
        function flush_pending(    entry) {
            if (!has_pending) return
            entry = pending_base
            if (pending_for_pid != "") {
                entry = entry ",for_pid=" pending_for_pid
            }
            entry = entry ")"
            if (!(entry in seen_entry)) {
                seen_entry[entry] = 1
                blocker_count++
                blockers[blocker_count] = entry
            }
            has_pending = 0
            pending_base = ""
            pending_for_pid = ""
        }
        function sanitize_token(s, max_len,    t) {
            t = sanitize_privacy(s)
            gsub(/"/, "\047", t)
            gsub(/;/, ",", t)
            if (max_len > 4 && length(t) > max_len) {
                t = substr(t, 1, max_len - 3)
                sub(/ +$/, "", t)
                t = t "..."
            }
            return t
        }
        {
            line = $0
            sub(/\r$/, "", line)
            trimmed = line
            sub(/^[ \t]+/, "", trimmed)
            sub(/[ \t]+$/, "", trimmed)
            if (trimmed == "") next

            if (trimmed ~ /^Assertion status system-wide:/) {
                flush_pending()
                saw_syswide = 1
                next
            }
            if (trimmed ~ /^No kernel assertions\.?$/) {
                flush_pending()
                kernel_str = "none"
                next
            }
            if (trimmed ~ /^Kernel Assertions:/) {
                flush_pending()
                kval = substr(trimmed, length("Kernel Assertions:") + 1)
                kval = sanitize_privacy(kval)
                kernel_str = (kval != "" ? kval : "none")
                next
            }
            if (trimmed ~ /^Idle sleep preventers:/) {
                flush_pending()
                pval = substr(trimmed, length("Idle sleep preventers:") + 1)
                pval = sanitize_privacy(pval)
                prev_str = (pval != "" ? pval : "unavailable")
                next
            }

            if (has_pending && trimmed ~ /^Created for PID:[ \t]*[0-9]+\.?$/) {
                cpid = trimmed
                sub(/^Created for PID:[ \t]*/, "", cpid)
                sub(/\.$/, "", cpid)
                if (cpid ~ /^[0-9]+$/) {
                    pending_for_pid = cpid
                }
                next
            }

            nt = split(trimmed, flds, /[ \t]+/)
            if (nt == 2 && flds[2] ~ /^[0-9]+$/) {
                if (flds[1] in blocking) {
                    flush_pending()
                    saw_syswide = 1
                    if ((flds[2] + 0) > 0) {
                        flag_val[flds[1]] = flds[2] + 0
                    }
                    next
                }
                if (flds[1] == "UserIsActive" || flds[1] == "BackgroundTask" ||
                    flds[1] == "ApplePushServiceTask" || flds[1] == "NetworkClientActive") {
                    flush_pending()
                    saw_syswide = 1
                    next
                }
            }

            if (trimmed ~ /^pid[ \t]+[0-9]+\(.+\):/) {
                flush_pending()
                lp = index(trimmed, "(")
                if (match(trimmed, /\):[ \t]+\[0x[0-9A-Fa-f]+\]/)) {
                    rp = RSTART
                } else {
                    rp = index(trimmed, "):")
                }
                if (lp > 4 && rp > lp) {
                    pid_s = substr(trimmed, 4, lp - 4)
                    gsub(/[ \t]+/, "", pid_s)
                    proc_raw = substr(trimmed, lp + 1, rp - lp - 1)
                    rest = substr(trimmed, rp + 2)
                    named_pos = index(rest, "named:")
                    meta = (named_pos > 0) ? substr(rest, 1, named_pos - 1) : rest
                    mt = split(meta, mtoks, /[ \t]+/)
                    atype = ""
                    for (i = 1; i <= mt; i++) {
                        if (mtoks[i] in blocking) {
                            atype = mtoks[i]
                            break
                        }
                    }
                    if (atype != "") {
                        aname_raw = ""
                        if (named_pos > 0) {
                            aname_raw = substr(rest, named_pos + 6)
                            sub(/^[ \t]+/, "", aname_raw)
                            sub(/[ \t]+$/, "", aname_raw)
                            if (substr(aname_raw, 1, 1) == "\"") {
                                aname_raw = substr(aname_raw, 2)
                                if (length(aname_raw) > 0 && substr(aname_raw, length(aname_raw), 1) == "\"") {
                                    aname_raw = substr(aname_raw, 1, length(aname_raw) - 1)
                                }
                            }
                        }
                        proc_clean = sanitize_token(proc_raw, 36)
                        if (proc_clean == "") proc_clean = "unknown"
                        aname_clean = sanitize_token(aname_raw, 64)
                        if (aname_clean == "") aname_clean = "unnamed"
                        pending_base = proc_clean "[" pid_s "]:" atype "(\"" aname_clean "\""
                        pending_for_pid = ""
                        has_pending = 1
                    }
                }
            }
        }
        END {
            flush_pending()
            flags_str = ""
            for (i = 1; i <= norder; i++) {
                k = order[i]
                if (k in flag_val) {
                    tok = k "=" flag_val[k]
                    flags_str = (flags_str == "" ? tok : flags_str "," tok)
                }
            }
            if (flags_str == "") {
                flags_str = saw_syswide ? "none" : "unavailable"
            }

            for (i = 2; i <= blocker_count; i++) {
                cur = blockers[i]
                j = i - 1
                while (j >= 1 && blockers[j] > cur) {
                    blockers[j + 1] = blockers[j]
                    j--
                }
                blockers[j + 1] = cur
            }
            show_n = (blocker_count < max_show) ? blocker_count : max_show
            omitted = (blocker_count > max_show) ? (blocker_count - max_show) : 0
            blockers_str = ""
            for (i = 1; i <= show_n; i++) {
                blockers_str = (blockers_str == "" ? blockers[i] : blockers_str "; " blockers[i])
            }
            if (omitted > 0 && blockers_str != "") {
                blockers_str = blockers_str " (+" omitted " more)"
            }
            if (blockers_str == "") {
                if (flags_str != "none" && flags_str != "unavailable") {
                    blockers_str = "system:" flags_str
                } else if (saw_syswide) {
                    blockers_str = "none"
                } else {
                    blockers_str = "unavailable"
                }
            }

            printf "FLAGS=%s\n", flags_str
            printf "BLOCKERS=%s\n", blockers_str
            printf "KERNEL=%s\n", kernel_str
            printf "PREVENTERS=%s\n", prev_str
        }
    '
}

PEN_STATUS=$(read_sysctl "hw.opd2404_pen_status")
if [ -z "$PEN_STATUS" ]; then
    PEN_STATUS=$(read_sysctl "hw.opd2404_pencil_status")
fi
PANEL_HZ=$(read_sysctl "hw.opd2404_panel_hz")
PANEL_AUTO_MIN_HZ=$(read_sysctl "hw.opd2404_panel_auto_min_hz")
CHARGE_LIMIT_PCT=$(read_sysctl "hw.opd2404_charge_limit_pct")
CHARGE_POLICY=$(read_sysctl "hw.opd2404_charge_policy_status")
THERMAL_PRESSURE=$(read_sysctl "hw.opd2404_thermal_pressure")
THERMAL_STATUS=$(read_sysctl "hw.opd2404_thermal_status")
CPUFREQ_STATUS=$(read_sysctl "hw.opd2404_cpufreq_status")
TOUCH_ROTATION=$(read_sysctl "hw.opd2404_touch_rotation")
ROTATE_LOCKED=$(read_default "org.opd2404.rotated" "Locked")
OSK_MODE=$(read_default "org.opd2404.osk" "OskMode")
PLATFORM_UUID=$("$IOREG_BIN" -rd1 -c IOPlatformExpertDevice 2>/dev/null |
    awk -F'"' '$2 == "IOPlatformUUID" && $4 ~ /^[[:xdigit:]-]+$/ { print $4; exit }')
AUTO_SLEEP_DELAY_SEC=$(read_powerd_default "AutoSleepDelaySec")
if [ -z "$AUTO_SLEEP_DELAY_SEC" ]; then
    AUTO_SLEEP_DELAY_SEC=$(read_companion_default "AutoSleepDelaySec")
fi
PERF_PROFILE=$(read_sysctl "hw.opd2404_perf_profile")
if [ -z "$PERF_PROFILE" ]; then
    PERF_PROFILE=$(read_powerd_default "PerfProfile")
fi
if [ -z "$PERF_PROFILE" ]; then
    PERF_PROFILE=$(read_companion_default "PerfProfile")
fi
TOUCH_MODE=$(read_sysctl "hw.opd2404_touch_mode")
if [ -z "$TOUCH_MODE" ]; then
    TOUCH_MODE=$(read_powerd_default "TouchMode")
fi
if [ -z "$TOUCH_MODE" ]; then
    TOUCH_MODE=$(read_companion_default "TouchMode")
fi
TOUCH_WAKE=$(read_sysctl "hw.opd2404_touch_wake")
if [ -z "$TOUCH_WAKE" ]; then
    TOUCH_WAKE=$(read_powerd_default "TouchWakeEnabled")
fi
if [ -z "$TOUCH_WAKE" ]; then
    TOUCH_WAKE=$(read_companion_default "TouchWakeEnabled")
fi
POGO_MAC_MODS=$(read_sysctl "hw.opd2404_pogo_mac_mods")
POGO_PALM_MS=$(read_sysctl "hw.opd2404_pogo_palm_ms")
if [ -z "$POGO_PALM_MS" ]; then
    POGO_PALM_MS=$(read_powerd_default "PogoPalmRejectMs")
fi
if [ -z "$POGO_PALM_MS" ]; then
    POGO_PALM_MS=$(read_companion_default "PogoPalmRejectMs")
fi
TORCH_PCT=$(read_sysctl "hw.opd2404_torch")
NIGHT_SHIFT_K=$(read_sysctl "hw.opd2404_night_shift_kelvin")
CRASHLOG_STATUS=$(read_sysctl "hw.opd2404_crashlog_status")

SLEEP_STATUS_RAW=$(read_sysctl "hw.opd2404_sleep_status")
if [ -n "$SLEEP_STATUS_RAW" ]; then
    SLEEP_STATUS=$(sanitize_diag_text "$SLEEP_STATUS_RAW")
    SLEEP_COUNTERS=$(extract_sleep_counters "$SLEEP_STATUS")
    [ -n "$SLEEP_COUNTERS" ] || SLEEP_COUNTERS="$SLEEP_STATUS"
else
    SLEEP_STATUS="unavailable"
    SLEEP_COUNTERS="unavailable"
fi

POWER_STATUS_RAW=$(read_sysctl "hw.opd2404_power_status")
if [ -n "$POWER_STATUS_RAW" ]; then
    POWER_STATUS=$(sanitize_diag_text "$POWER_STATUS_RAW")
else
    POWER_PARTS=""
    DISPLAY_SLEEP_FLAG=$(read_sysctl "hw.opd2404_display_sleep")
    KERNEL_LPM_FLAG=$(read_sysctl "hw.opd2404_lpm")
    KERNEL_KEEPAWAKE_FLAG=$(read_sysctl "hw.opd2404_keepawake")
    USB_STATUS_RAW=$(read_sysctl "hw.opd2404_usb_status")
    DP_STATUS_RAW=$(read_sysctl "hw.opd2404_dp_status")
    if [ -n "$DISPLAY_SLEEP_FLAG" ]; then
        POWER_PARTS="${POWER_PARTS:+$POWER_PARTS }display_sleep=$DISPLAY_SLEEP_FLAG"
    fi
    if [ -n "$KERNEL_LPM_FLAG" ]; then
        POWER_PARTS="${POWER_PARTS:+$POWER_PARTS }lpm=$KERNEL_LPM_FLAG"
    fi
    if [ -n "$KERNEL_KEEPAWAKE_FLAG" ]; then
        POWER_PARTS="${POWER_PARTS:+$POWER_PARTS }keepawake=$KERNEL_KEEPAWAKE_FLAG"
    fi
    if [ -n "$USB_STATUS_RAW" ]; then
        USB_HOST_DEVS=$(printf '%s\n' "$USB_STATUS_RAW" | LC_ALL=C awk '
            {
                s = $0
                p = index(s, "xhci:")
                if (p > 0) s = substr(s, p)
                if (match(s, /devs=[0-9]+/)) {
                    printf "%s", substr(s, RSTART + 5, RLENGTH - 5)
                }
            }
        ')
        if [ -n "$USB_HOST_DEVS" ]; then
            POWER_PARTS="${POWER_PARTS:+$POWER_PARTS }usb_host_devs=$USB_HOST_DEVS"
        fi
    fi
    if [ -n "$DP_STATUS_RAW" ]; then
        DP_ACTIVE_FLAG=$(printf '%s\n' "$DP_STATUS_RAW" | LC_ALL=C awk '
            function has_one(s, tok,    rest, pos, pre, nxt) {
                rest = s
                while ((pos = index(rest, tok)) > 0) {
                    pre = (pos > 1) ? substr(rest, pos - 1, 1) : ""
                    nxt = substr(rest, pos + length(tok), 1)
                    if ((pre == "" || pre !~ /^[0-9A-Za-z_]$/) && (nxt == "" || nxt !~ /^[0-9]$/)) {
                        return 1
                    }
                    rest = substr(rest, pos + length(tok))
                }
                return 0
            }
            {
                if (has_one($0, "ext: conn=1") || has_one($0, "dpu: on=1") || has_one($0, "hpd=1")) {
                    printf "1"
                } else {
                    printf "0"
                }
            }
        ')
        if [ -n "$DP_ACTIVE_FLAG" ]; then
            POWER_PARTS="${POWER_PARTS:+$POWER_PARTS }dp_active=$DP_ACTIVE_FLAG"
        fi
    fi
    if [ -n "$POWER_PARTS" ]; then
        POWER_STATUS=$(sanitize_diag_text "$POWER_PARTS")
    else
        POWER_STATUS="unavailable"
    fi
fi

PMSET_RAW=$("$PMSET_BIN" -g assertions 2>/dev/null || true)
if [ -n "$PMSET_RAW" ]; then
    PMSET_PARSED=$(parse_pmset_assertions "$PMSET_RAW")
    SLEEP_ASSERTION_FLAGS=$(printf '%s\n' "$PMSET_PARSED" | sed -n 's/^FLAGS=//p')
    SLEEP_BLOCKERS=$(printf '%s\n' "$PMSET_PARSED" | sed -n 's/^BLOCKERS=//p')
    SLEEP_KERNEL_ASSERTIONS=$(printf '%s\n' "$PMSET_PARSED" | sed -n 's/^KERNEL=//p')
    IDLE_SLEEP_PREVENTERS=$(printf '%s\n' "$PMSET_PARSED" | sed -n 's/^PREVENTERS=//p')
else
    SLEEP_ASSERTION_FLAGS="unavailable"
    SLEEP_BLOCKERS="unavailable"
    SLEEP_KERNEL_ASSERTIONS="unavailable"
    IDLE_SLEEP_PREVENTERS="unavailable"
fi

[ -n "$PEN_STATUS" ] || PEN_STATUS="unavailable"
[ -n "$PANEL_HZ" ] || PANEL_HZ="unavailable"
[ -n "$PANEL_AUTO_MIN_HZ" ] || PANEL_AUTO_MIN_HZ="unavailable"
[ -n "$CHARGE_LIMIT_PCT" ] || CHARGE_LIMIT_PCT="unavailable"
[ -n "$CHARGE_POLICY" ] || CHARGE_POLICY="unavailable"
[ -n "$THERMAL_PRESSURE" ] || THERMAL_PRESSURE="unavailable"
[ -n "$THERMAL_STATUS" ] || THERMAL_STATUS="unavailable"
[ -n "$CPUFREQ_STATUS" ] || CPUFREQ_STATUS="unavailable"
[ -n "$TOUCH_ROTATION" ] || TOUCH_ROTATION="unavailable"
[ -n "$ROTATE_LOCKED" ] || ROTATE_LOCKED="1"
if [ -z "$OSK_MODE" ]; then
    if [ -d "/Library/Input Methods/PadTouchKeyboard.app" ]; then
        OSK_MODE="focus"
    else
        OSK_MODE="always"
    fi
fi
[ -n "$AUTO_SLEEP_DELAY_SEC" ] || AUTO_SLEEP_DELAY_SEC="0"
[ -n "$PERF_PROFILE" ] || PERF_PROFILE="1"
[ -n "$TOUCH_MODE" ] || TOUCH_MODE="0"
[ -n "$TOUCH_WAKE" ] || TOUCH_WAKE="1"
[ -n "$POGO_MAC_MODS" ] || POGO_MAC_MODS="unavailable"
[ -n "$POGO_PALM_MS" ] || POGO_PALM_MS="300"
[ -n "$TORCH_PCT" ] || TORCH_PCT="unavailable"
[ -n "$NIGHT_SHIFT_K" ] || NIGHT_SHIFT_K="unavailable"
[ -n "$CRASHLOG_STATUS" ] || CRASHLOG_STATUS="unavailable"
[ -n "$SLEEP_STATUS" ] || SLEEP_STATUS="unavailable"
[ -n "$SLEEP_COUNTERS" ] || SLEEP_COUNTERS="unavailable"
[ -n "$POWER_STATUS" ] || POWER_STATUS="unavailable"
[ -n "$SLEEP_ASSERTION_FLAGS" ] || SLEEP_ASSERTION_FLAGS="unavailable"
[ -n "$SLEEP_BLOCKERS" ] || SLEEP_BLOCKERS="unavailable"
[ -n "$SLEEP_KERNEL_ASSERTIONS" ] || SLEEP_KERNEL_ASSERTIONS="unavailable"
[ -n "$IDLE_SLEEP_PREVENTERS" ] || IDLE_SLEEP_PREVENTERS="unavailable"

if [ "$CHECK_MODE" -eq 1 ]; then
    READY_COUNT=0
    TOTAL_COUNT=8

    check_item() {
        label="$1"
        val="$2"
        if [ "$val" != "unavailable" ]; then
            READY_COUNT=$((READY_COUNT + 1))
            printf '[OK]  %-16s %s\n' "$label" "$val"
        else
            printf '[N/A] %-16s unavailable\n' "$label"
        fi
    }

    printf 'OnePlus Pad Pro (OPD2404 / OPD2403) Quick Health Check (read-only)\n'
    check_item "display_hz" "$PANEL_HZ"
    check_item "charge_policy" "$CHARGE_POLICY"
    check_item "thermal" "$THERMAL_STATUS"
    check_item "cpufreq" "$CPUFREQ_STATUS"
    check_item "touch_rotation" "$TOUCH_ROTATION"
    check_item "night_shift" "$NIGHT_SHIFT_K"
    check_item "pen_stylus" "$PEN_STATUS"
    check_item "crashlog" "$CRASHLOG_STATUS"
    printf 'Summary: ready=%d/%d osk_mode=%s rotate_locked=%s\n' \
        "$READY_COUNT" "$TOTAL_COUNT" "$OSK_MODE" "$ROTATE_LOCKED"
    printf 'Sleep Counters:  %s\n' "$SLEEP_COUNTERS"
    printf 'Sleep Blockers:  %s\n' "$SLEEP_BLOCKERS"
elif [ "$JSON_MODE" -eq 1 ]; then
    printf '{'
    printf '"read_only":true,'
    printf '"pen_status":"%s",' "$(json_escape "$PEN_STATUS")"
    printf '"panel_hz":"%s",' "$(json_escape "$PANEL_HZ")"
    printf '"panel_auto_min_hz":"%s",' "$(json_escape "$PANEL_AUTO_MIN_HZ")"
    printf '"charge_limit_pct":"%s",' "$(json_escape "$CHARGE_LIMIT_PCT")"
    printf '"charge_policy_status":"%s",' "$(json_escape "$CHARGE_POLICY")"
    printf '"thermal_pressure":"%s",' "$(json_escape "$THERMAL_PRESSURE")"
    printf '"thermal_status":"%s",' "$(json_escape "$THERMAL_STATUS")"
    printf '"cpufreq_status":"%s",' "$(json_escape "$CPUFREQ_STATUS")"
    printf '"touch_rotation_deg":"%s",' "$(json_escape "$TOUCH_ROTATION")"
    printf '"auto_rotate_locked":"%s",' "$(json_escape "$ROTATE_LOCKED")"
    printf '"osk_mode":"%s",' "$(json_escape "$OSK_MODE")"
    printf '"auto_sleep_delay_sec":"%s",' "$(json_escape "$AUTO_SLEEP_DELAY_SEC")"
    printf '"perf_profile":"%s",' "$(json_escape "$PERF_PROFILE")"
    printf '"touch_mode":"%s",' "$(json_escape "$TOUCH_MODE")"
    printf '"touch_wake":"%s",' "$(json_escape "$TOUCH_WAKE")"
    printf '"pogo_mac_mods":"%s",' "$(json_escape "$POGO_MAC_MODS")"
    printf '"pogo_palm_ms":"%s",' "$(json_escape "$POGO_PALM_MS")"
    printf '"torch_pct":"%s",' "$(json_escape "$TORCH_PCT")"
    printf '"night_shift_kelvin":"%s",' "$(json_escape "$NIGHT_SHIFT_K")"
    printf '"crashlog_status":"%s",' "$(json_escape "$CRASHLOG_STATUS")"
    printf '"sleep_status":"%s",' "$(json_escape "$SLEEP_STATUS")"
    printf '"sleep_counters":"%s",' "$(json_escape "$SLEEP_COUNTERS")"
    printf '"power_status":"%s",' "$(json_escape "$POWER_STATUS")"
    printf '"sleep_assertion_flags":"%s",' "$(json_escape "$SLEEP_ASSERTION_FLAGS")"
    printf '"sleep_blockers":"%s",' "$(json_escape "$SLEEP_BLOCKERS")"
    printf '"sleep_kernel_assertions":"%s",' "$(json_escape "$SLEEP_KERNEL_ASSERTIONS")"
    printf '"idle_sleep_preventers":"%s"' "$(json_escape "$IDLE_SLEEP_PREVENTERS")"
    printf '}\n'
else
    printf 'OnePlus Pad Pro (OPD2404 / OPD2403) Read-Only Hardware Diagnostics\n'
    printf '==================================================================\n'
    printf 'Pen / Stylus:        %s\n' "$PEN_STATUS"
    printf 'Panel Refresh:       %s Hz (auto_min_hz=%s)\n' "$PANEL_HZ" "$PANEL_AUTO_MIN_HZ"
    printf 'Charge Limit:        %s%%\n' "$CHARGE_LIMIT_PCT"
    printf 'Charge Policy:       %s\n' "$CHARGE_POLICY"
    printf 'Thermal Pressure:    %s\n' "$THERMAL_PRESSURE"
    printf 'Thermal Sensors:     %s\n' "$THERMAL_STATUS"
    printf 'CPU Frequency:       %s\n' "$CPUFREQ_STATUS"
    printf 'Touch Rotation:      %s deg (rotate_locked=%s)\n' "$TOUCH_ROTATION" "$ROTATE_LOCKED"
    printf 'OSK Mode:            %s\n' "$OSK_MODE"
    if [ "$AUTO_SLEEP_DELAY_SEC" = "0" ]; then
        printf 'Auto Sleep Delay:    off\n'
    else
        printf 'Auto Sleep Delay:    %s s\n' "$AUTO_SLEEP_DELAY_SEC"
    fi
    case "$PERF_PROFILE" in
        0) printf 'Power Profile:       eco\n' ;;
        2) printf 'Power Profile:       boost\n' ;;
        *) printf 'Power Profile:       balanced\n' ;;
    esac
    if [ "$TOUCH_MODE" = "1" ]; then
        printf 'Touch Mode:          trackpad\n'
    else
        printf 'Touch Mode:          direct\n'
    fi
    printf 'Touch Wake:          %s\n' "$TOUCH_WAKE"
    printf 'Pogo Mac Modifiers:  %s\n' "$POGO_MAC_MODS"
    printf 'Pogo Palm Reject:    %s ms\n' "$POGO_PALM_MS"
    printf 'Rear Torch:          %s%%\n' "$TORCH_PCT"
    printf 'Night Shift:         %s K\n' "$NIGHT_SHIFT_K"
    printf 'Crashlog Blackbox:   %s\n' "$CRASHLOG_STATUS"
    printf 'Sleep Counters:      %s\n' "$SLEEP_COUNTERS"
    printf 'Power Status:        %s\n' "$POWER_STATUS"
    printf 'Sleep Assertions:    %s\n' "$SLEEP_ASSERTION_FLAGS"
    printf 'Sleep Blockers:      %s\n' "$SLEEP_BLOCKERS"
    printf 'Kernel Assertions:   %s\n' "$SLEEP_KERNEL_ASSERTIONS"
    printf 'Idle Preventers:     %s\n' "$IDLE_SLEEP_PREVENTERS"
fi
