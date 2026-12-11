"""Readable pass/fail report for the optical rig run."""

from __future__ import annotations

from dataclasses import dataclass, field


@dataclass
class Row:
    condition: str
    metric: str
    value: str
    threshold: str
    verdict: str  # PASS / WARN / FAIL / INFO


@dataclass
class RigReport:
    header: dict = field(default_factory=dict)
    rows: list[Row] = field(default_factory=list)

    def add(self, condition: str, metric: str, value, threshold, verdict: str) -> None:
        self.rows.append(Row(condition, metric, str(value), str(threshold), verdict))

    def record_pass(self, condition: str, metric: str, value, threshold, ok: bool) -> bool:
        self.add(condition, metric, value, threshold, "PASS" if ok else "FAIL")
        return ok

    def warn(self, condition: str, message: str) -> None:
        self.rows.append(Row(condition, "warning", message, "", "WARN"))

    def info(self, condition: str, metric: str, value) -> None:
        self.rows.append(Row(condition, metric, str(value), "", "INFO"))

    def render(self) -> str:
        lines = ["", "=" * 100, "OPTICAL RIG REPORT"]
        for key, value in self.header.items():
            lines.append(f"  {key}: {value}")
        lines.append("=" * 100)
        widths = [34, 26, 18, 14, 6]
        columns = ("condition", "metric", "value", "threshold", "mark")
        lines.append(" | ".join(name.ljust(width) for name, width in zip(columns, widths)))
        lines.append("-+-".join("-" * width for width in widths))
        for row in self.rows:
            cells = (row.condition, row.metric, row.value, row.threshold, row.verdict)
            lines.append(" | ".join(str(cell)[:width].ljust(width) for cell, width in zip(cells, widths)))
        lines.append("=" * 100)
        return "\n".join(lines)
