"""Timing contracts: the same contracts.toml the on-target guardian reads."""
from __future__ import annotations

import tomllib
from dataclasses import dataclass
from pathlib import Path

DEFAULTS = {
    "dose_cycle": {"max_us": 2000, "description": "Dose cycle completes within 2 ms"},
    "dose_period": {"period_us": 10000, "max_jitter_us": 3000,
                    "description": "Dose loop runs every 10 ms with at most 3 ms jitter"},
    "restart": {"max_us": 50000, "description": "Crashed component restarted within 50 ms"},
    "heartbeat": {"max_gap_us": 150000, "description": "Heartbeat at least every 150 ms"},
}


@dataclass(frozen=True)
class Contracts:
    raw: dict

    @property
    def cycle_max_us(self) -> int:
        return int(self.raw["dose_cycle"]["max_us"])

    @property
    def period_us(self) -> int:
        return int(self.raw["dose_period"]["period_us"])

    @property
    def jitter_max_us(self) -> int:
        return int(self.raw["dose_period"]["max_jitter_us"])

    def describe(self, name: str) -> str:
        return str(self.raw.get(name, {}).get("description", name))


def load(path: str | Path | None = None) -> Contracts:
    merged = {k: dict(v) for k, v in DEFAULTS.items()}
    candidates = [Path(path)] if path else [Path("contracts.toml"),
                                            Path(__file__).resolve().parents[2] / "contracts.toml"]
    for p in candidates:
        if p.is_file():
            with open(p, "rb") as f:
                data = tomllib.load(f)
            for section, values in data.items():
                if isinstance(values, dict):
                    merged.setdefault(section, {}).update(values)
            break
    return Contracts(merged)
