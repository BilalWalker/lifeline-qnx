"""Markdown incident reports: what broke, the evidence, the fix, the proof."""
from __future__ import annotations

from .analyzer import Analysis


def incident_markdown(incident: dict, an: Analysis, after: Analysis | None = None,
                      applied: str | None = None) -> str:
    out = [f"# Incident {incident.get('id', '?')}: `{incident.get('contract', '?')}` contract broken", ""]
    out.append(f"* **Measured:** {incident.get('measured_us')} µs, "
               f"**limit:** {incident.get('limit_us')} µs (cycle {incident.get('cycle_seq')})")
    out.append(f"* **Platform:** {incident.get('platform', '?')}")
    cfg = incident.get("config", {})
    if cfg:
        out.append("* **Configuration at the time:** " +
                   ", ".join(f"`{k}={v}`" for k, v in cfg.items()))
    out.append(f"* **Flight recorder:** {incident.get('flight_events', 0)} events"
               + (f", kernel trace `{incident['kernel_trace']}`" if incident.get("kernel_trace") else ""))
    out.append("")
    out.append("## Impact")
    out.append(f"{an.cycles_late} of {an.cycles_total} recorded dose cycles missed the "
               f"{an.contract_cycle_us} µs budget (p99 {an.latency_p99_us:.0f} µs, "
               f"max {an.latency_max_us:.0f} µs). The pump driver kept the last commanded "
               f"rate running throughout, so delivery continued, but the controller's "
               f"reaction time was not guaranteed.")
    out.append("")
    if not an.findings:
        out.append("## Root cause")
        out.append("No late cycles in the recorded window.")
    for f in an.findings:
        out.append(f"## Root cause: {f.title}")
        out.append(f.summary)
        out.append("")
        if f.evidence:
            out.append("Worst cycle, relative to its start:")
            out.append("```")
            out.extend(f.evidence[-30:])
            out.append("```")
        if f.fixes:
            out.append("### Fix")
            for i, fx in enumerate(f.fixes, 1):
                out.append(f"{i}. {fx['what']} — {fx.get('why', '')}")
        out.append("")
    if after is not None:
        out.append("## Verification")
        if applied:
            out.append(f"Applied: {applied}")
        out.append(f"After the fix: {after.cycles_late} late cycles of {after.cycles_total}, "
                   f"p99 {after.latency_p99_us:.0f} µs, max {after.latency_max_us:.0f} µs — "
                   f"**{'PASS' if after.passed else 'FAIL'}**.")
    return "\n".join(out) + "\n"
