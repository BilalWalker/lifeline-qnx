# timeline.awk: print one process's part of a traceprinter dump as a
# timeline in microseconds, relative to the first line printed.
#
#   traceprinter -f inv.kev > inv.txt
#   awk -v pid=1544213 -f timeline.awk inv.txt
#   awk -v pid=1544213 -v from='client send 39' -v to='client reply 39' -f timeline.awk inv.txt
#
# Shows thread state changes (THREADY, THRUNNING, THREPLY, ...) of that pid
# and every user string event (TraceEvent _NTO_TRACE_INSERTUSRSTREVENT).
function hex(s,   i, n) {             # portable: mawk has no strtonum
    n = 0
    for (i = 1; i <= length(s); i++)
        n = n * 16 + index("0123456789abcdef", tolower(substr(s, i, 1))) - 1
    return n
}
/TRACE_CYCLES_PER_SEC::/ { cps = $NF + 0 }
/^t:0x/ {
    is_user = ($0 ~ /USREVENT/)
    is_ours = ($0 ~ ("pid:" pid " ")) && ($0 ~ /THREAD +:TH/)
    if (!is_user && !is_ours) next
    if (is_user) { match($0, /STR:"[^"]*"/); what = substr($0, RSTART + 5, RLENGTH - 6) }
    if (from != "" && !on) { if (is_user && index(what, from)) on = 1; else next }
    t = hex(substr($1, 5))   # "t:0x..."
    if (!t0) t0 = t
    if (!is_user) {
        match($0, /:TH[A-Z_]+/); st = substr($0, RSTART + 3, RLENGTH - 3)
        match($0, /tid:[0-9]+/); what = "tid " substr($0, RSTART + 4, RLENGTH - 4) "  " st
    } else what = "\"" what "\""
    printf "%+10.1f us  %s\n", (t - t0) * 1e6 / cps, what
    if (to != "" && is_user && index(what, to)) exit
}
