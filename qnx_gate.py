#!/usr/bin/env python3

import argparse
import html
import math
import sys
from pathlib import Path


DESIGNS = ("sem", "cv", "msg_fixed", "msg", "lock")


def percentile(values, fraction):
    ordered = sorted(values)
    if not ordered:
        raise ValueError("cannot calculate a percentile for an empty sample")
    rank = max(1, math.ceil(fraction * len(ordered)))
    return ordered[rank - 1]


def median(values):
    ordered = sorted(values)
    if not ordered:
        raise ValueError("cannot calculate a median for an empty sample")
    middle = len(ordered) // 2
    if len(ordered) % 2:
        return ordered[middle]
    return (ordered[middle - 1] + ordered[middle]) / 2.0


def parse_csv(paths):
    pooled = {}
    diagnosis_counts = {}
    has_diagnosis_column = True
    for path_text in paths:
        path = Path(path_text)
        with path.open("r", encoding="utf-8", newline="") as source:
            header = source.readline().rstrip("\r\n").split(",")
            required = [
                "mode",
                "load_ms",
                "iter",
                "latency_us",
            ]
            has_load_flag = header == required + ["load_ran_before_reply"]
            if header != required and not has_load_flag:
                raise ValueError(
                    "{}: expected header {} or {}, got {}".format(
                        path,
                        ",".join(required),
                        ",".join(required + ["load_ran_before_reply"]),
                        ",".join(header),
                    )
                )
            has_diagnosis_column = has_diagnosis_column and has_load_flag

            for line_number, line in enumerate(source, start=2):
                if not line.strip() or line.startswith("summary"):
                    continue
                fields = [field.strip() for field in line.rstrip("\r\n").split(",")]
                expected_length = len(required) + int(has_load_flag)
                if len(fields) != expected_length:
                    raise ValueError(
                        "{}:{}: expected {} fields, got {}".format(
                            path, line_number, expected_length, len(fields)
                        )
                    )
                mode, load_text, iter_text, latency_text = fields[:4]
                try:
                    load_ms = int(load_text)
                    int(iter_text)
                    latency_ms = float(latency_text) / 1000.0
                    inversion = int(fields[4]) if has_load_flag else None
                except ValueError as error:
                    raise ValueError(
                        "{}:{}: invalid numeric field ({})".format(
                            path, line_number, error
                        )
                    ) from error
                if mode not in DESIGNS:
                    raise ValueError(
                        "{}:{}: unknown mode {!r}".format(path, line_number, mode)
                    )
                if inversion is not None and inversion not in (0, 1):
                    raise ValueError(
                        "{}:{}: load_ran_before_reply must be 0 or 1".format(
                            path, line_number
                        )
                    )
                key = (mode, load_ms)
                pooled.setdefault(
                    key,
                    {
                        "latencies": [],
                        "hits": 0 if has_load_flag else None,
                    },
                )
                pooled[key]["latencies"].append(latency_ms)
                if inversion is not None:
                    if pooled[key]["hits"] is not None:
                        pooled[key]["hits"] += inversion
                    if load_ms > 0:
                        counts = diagnosis_counts.setdefault(
                            mode, {"hits": 0, "total": 0}
                        )
                        counts["hits"] += inversion
                        counts["total"] += 1
                else:
                    pooled[key]["hits"] = None
    return pooled, diagnosis_counts, has_diagnosis_column


def compute_stats(pooled):
    stats = {}
    for key, values in pooled.items():
            latencies = values["latencies"]
            stats[key] = {
                "median": median(latencies),
                "p95": percentile(latencies, 0.95),
                "max": max(latencies),
                "inversion_hits": values["hits"],
            }
    return stats


def stat_name_for(stat):
    if stat not in ("p95", "median", "max"):
        raise ValueError("unknown stat")
    return stat


def format_ms(value):
    if value is None:
        return "n/a"
    if abs(value - round(value)) < 0.0005:
        return "{:.0f}".format(value)
    return "{:.3f}".format(value)


def print_timer_msg_fixed_diagnostic(paths):
    pooled_samples = []
    file_medians = []
    for path_text in paths:
        path = Path(path_text)
        file_samples = []
        with path.open("r", encoding="utf-8", newline="") as source:
            header = source.readline()
            for line in source:
                if not line.strip() or line.startswith("summary"):
                    continue
                fields = [field.strip() for field in line.rstrip("\r\n").split(",")]
                if len(fields) >= 4 and fields[0] == "msg_fixed" and fields[1] == "5":
                    latency_ms = float(fields[3]) / 1000.0
                    pooled_samples.append(latency_ms)
                    file_samples.append(latency_ms)
        file_medians.append((path.name, median(file_samples)))

    pooled_samples.sort()
    pooled_median = (
        pooled_samples[149] + pooled_samples[150]
    ) / 2.0
    print()
    print("Diagnostic: timer msg_fixed load 5")
    print("sorted pooled sample count: {}".format(len(pooled_samples)))
    print(
        "150th: {:.3f} ms; 151st: {:.3f} ms; pooled median: {:.3f} ms".format(
            pooled_samples[149], pooled_samples[150], pooled_median
        )
    )
    print(
        "per-file medians: {}".format(
            ", ".join(
                "{} {:.3f} ms".format(name, value)
                for name, value in file_medians
            )
        )
    )


def breaking_load_text(designs, loads, stats, deadline, selected_stat):
    texts = {}
    max_load = max(loads) if loads else None
    for design in designs:
        breaking = None
        for load in loads:
            sample = stats.get((design, load))
            if sample is None or sample[selected_stat] > deadline:
                breaking = load
                break
        if breaking is None:
            texts[design] = (
                "no FAIL up to {} ms".format(max_load)
                if max_load is not None
                else "no tested loads"
            )
        else:
            if breaking == loads[0]:
                texts[design] = "FAIL already at {} ms".format(breaking)
            else:
                previous_load_index = loads.index(breaking) - 1
                previous_load = loads[previous_load_index]
                texts[design] = "first FAIL at {} ms (PASS at {} ms)".format(
                    breaking, previous_load
                )
    return texts


def diagnosis_lines(designs, stats, diagnosis_counts, deadline, selected_stat):
    lines = []
    present_designs = {
        design
        for design, _load in stats
    }
    for design in designs:
        if design not in present_designs:
            continue
        counts = diagnosis_counts.get(design, {"hits": 0, "total": 0})
        line = "{}: load thread ran before the reply in {} of {} samples (loads > 0)".format(
            design, counts["hits"], counts["total"]
        )
        fails = any(
            mode == design and sample[selected_stat] > deadline
            for (mode, _load), sample in stats.items()
        )
        if fails and counts["hits"] > 0:
            line += (
                "\n  -> consistent with priority inversion: the load thread ran "
                "before the client got its reply."
            )
        elif counts["hits"] == 0:
            line += "\n  -> no sign of the load thread running before the reply."
        lines.append(line)
    return lines


def print_table(designs, loads, stats, deadline, selected_stat):
    headers = ["design"] + ["{} ms".format(load) for load in loads]
    rows = []
    all_pass = True

    for design in designs:
        row = [design]
        for load in loads:
            sample = stats.get((design, load))
            if sample is None:
                row.append("n/a")
                all_pass = False
            else:
                value = sample[selected_stat]
                passed = value <= deadline
                if not passed:
                    all_pass = False
                row.append("{} ms {}".format(format_ms(value), "PASS" if passed else "FAIL"))
        rows.append(row)

    widths = [
        max(len(headers[index]), *(len(row[index]) for row in rows))
        for index in range(len(headers))
    ]
    print("  ".join(headers[index].ljust(widths[index]) for index in range(len(headers))))
    print("  ".join("-" * widths[index] for index in range(len(headers))))
    for row in rows:
        print("  ".join(row[index].ljust(widths[index]) for index in range(len(row))))

    print()
    print("Breaking load:")
    breaking_texts = breaking_load_text(
        designs, loads, stats, deadline, selected_stat
    )
    for design in designs:
        print("{}: {}".format(design, breaking_texts[design]))

    print()
    print("Pooled statistics:")
    print("design  load_ms  median_ms  p95_ms  max_ms  inversion_hits")
    for design in designs:
        for load in loads:
            sample = stats.get((design, load))
            if sample is None:
                inversion = "n/a"
                median_value = p95_value = max_value = "n/a"
            else:
                median_value = format_ms(sample["median"])
                p95_value = format_ms(sample["p95"])
                max_value = format_ms(sample["max"])
                inversion = (
                    "n/a"
                    if load == 0 or sample["inversion_hits"] is None
                    else str(sample["inversion_hits"])
                )
            print(
                "{}  {}  {}  {}  {}  {}".format(
                    design,
                    load,
                    median_value,
                    p95_value,
                    max_value,
                    inversion,
                )
            )
    return all_pass


def svg_line_chart(designs, loads, stats, deadline):
    width = 1000
    height = 460
    margin_left = 80
    margin_right = 40
    margin_top = 30
    margin_bottom = 75
    plot_width = width - margin_left - margin_right
    plot_height = height - margin_top - margin_bottom

    values = [deadline]
    for design in designs:
        for load in loads:
            sample = stats.get((design, load))
            if sample is not None:
                values.append(sample["p95"])
    maximum = max(values)
    y_max = max(10.0, math.ceil(maximum / 10.0) * 10.0)
    if loads:
        x_min = 0
        x_max = max(loads)
    else:
        x_min = x_max = 0

    def x_position(load):
        if x_max == x_min:
            return margin_left + plot_width / 2
        return margin_left + (load - x_min) * plot_width / (x_max - x_min)

    def y_position(value):
        return margin_top + plot_height - (value * plot_height / y_max)

    colors = {
        "sem": "#2563eb",
        "cv": "#16a34a",
        "msg_fixed": "#9333ea",
        "msg": "#ea580c",
        "lock": "#0891b2",
    }
    parts = [
        '<svg xmlns="http://www.w3.org/2000/svg" width="{}" height="{}" '
        'viewBox="0 0 {} {}" role="img" aria-label="p95 latency by load">'.format(
            width, height, width, height
        )
    ]
    tick = 0
    while tick <= y_max:
        y_value = float(tick)
        y = y_position(y_value)
        parts.append(
            '<line x1="{:.1f}" y1="{:.1f}" x2="{:.1f}" y2="{:.1f}" '
            'stroke="#d1d5db" stroke-width="1"/>'.format(
                margin_left, y, margin_left + plot_width, y
            )
        )
        parts.append(
            '<text x="{:.1f}" y="{:.1f}" text-anchor="end" font-size="12">'
            "{}</text>".format(
                margin_left - 8, y + 4, format_ms(y_value)
            )
        )
        tick += 10
    for load in loads:
        x = x_position(load)
        parts.append(
            '<line x1="{:.1f}" y1="{:.1f}" x2="{:.1f}" y2="{:.1f}" '
            'stroke="#e5e7eb" stroke-width="1"/>'.format(
                x, margin_top, x, margin_top + plot_height
            )
        )
        parts.append(
            '<text x="{:.1f}" y="{:.1f}" text-anchor="middle" font-size="12">'
            "{}</text>".format(
                x, margin_top + plot_height + 22, load
            )
        )
    parts.append(
        '<text x="{:.1f}" y="{:.1f}" text-anchor="middle" '
        'font-size="13">load (ms)</text>'.format(
            margin_left + plot_width / 2,
            margin_top + plot_height + 48,
        )
    )
    parts.append(
        '<text x="16" y="{:.1f}" text-anchor="middle" '
        'font-size="13" transform="rotate(-90 16 {:.1f})">'
        "p95 latency (ms)</text>".format(
            margin_top + plot_height / 2,
            margin_top + plot_height / 2,
        )
    )

    deadline_y = y_position(deadline)
    parts.append(
        '<line x1="{:.1f}" y1="{:.1f}" x2="{:.1f}" y2="{:.1f}" '
        'stroke="#dc2626" stroke-width="2" stroke-dasharray="6 4"/>'.format(
            margin_left, deadline_y, margin_left + plot_width, deadline_y
        )
    )
    parts.append(
        '<text x="{:.1f}" y="{:.1f}" text-anchor="start" font-size="12" '
        'fill="#dc2626">deadline {} ms</text>'.format(
            margin_left + 8, deadline_y - 6, format_ms(deadline)
        )
    )

    ordered_designs = [design for design in designs if design != "msg"]
    if "msg" in designs:
        ordered_designs.append("msg")

    for design in ordered_designs:
        points = []
        for load in loads:
            sample = stats.get((design, load))
            if sample is not None:
                points.append(
                    (x_position(load), y_position(sample["p95"]), sample["p95"])
                )
        if len(points) > 1:
            point_text = " ".join("{:.1f},{:.1f}".format(x, y) for x, y, _ in points)
            stroke_width = "4" if design == "msg" else "3"
            dash_style = ' stroke-dasharray="8 5"' if design == "msg" else ""
            parts.append(
                '<polyline points="{}" fill="none" stroke="{}" '
                'stroke-width="{}"{}/>'.format(
                    point_text,
                    colors.get(design, "#111827"),
                    stroke_width,
                    dash_style,
                )
            )
        for x, y, value in points:
            parts.append(
                '<circle cx="{:.1f}" cy="{:.1f}" r="4" fill="{}"/>'.format(
                    x, y, colors.get(design, "#111827")
                )
            )
        if points:
            legend_x = margin_left + list(designs).index(design) * 172
            parts.append(
                '<line x1="{:.1f}" y1="{:.1f}" x2="{:.1f}" y2="{:.1f}" '
                'stroke="{}" stroke-width="3"/>'.format(
                    legend_x, height - 12, legend_x + 25, height - 12,
                    colors.get(design, "#111827")
                )
            )
            parts.append(
                '<text x="{:.1f}" y="{:.1f}" font-size="12">{}</text>'.format(
                    legend_x + 30, height - 8, html.escape(design)
                )
            )
    parts.append("</svg>")
    return "".join(parts)


def write_html(
    path_text,
    designs,
    loads,
    stats,
    deadline,
    selected_stat,
    diagnosis=None,
):
    table_headers = ["design"] + ["{} ms".format(load) for load in loads]
    table_rows = []
    for design in designs:
        cells = []
        for load in loads:
            sample = stats.get((design, load))
            if sample is None:
                cells.append('<td class="na">n/a</td>')
            else:
                value = sample[selected_stat]
                passed = value <= deadline
                state = "pass" if passed else "fail"
                label = "PASS" if passed else "FAIL"
                cells.append(
                    '<td class="{}">{} ms<br>{}</td>'.format(
                        state, format_ms(value), label
                    )
                )
        table_rows.append(
            "<tr><th>{}</th>{}</tr>".format(
                html.escape(design), "".join(cells)
            )
        )

    breaking_items = []
    breaking_texts = breaking_load_text(
        designs, loads, stats, deadline, selected_stat
    )
    for design in designs:
        breaking_items.append(
            "<li><strong>{}</strong>: {}</li>".format(
                html.escape(design),
                html.escape(breaking_texts[design]),
            )
        )

    diagnosis_items = ""
    diagnosis_section = ""
    if diagnosis is not None:
        diagnosis_items = "".join(
            "<li>{}</li>".format(
                "<br>".join(html.escape(part) for part in line.splitlines())
            )
            for line in diagnosis
        )
        diagnosis_section = (
            "<h2>Diagnosis</h2>\n<ul>{}</ul>".format(diagnosis_items)
        )

    document = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<title>QNX Latency Gate</title>
<style>
body{{font-family:system-ui,sans-serif;margin:24px;color:#111827}}
table{{border-collapse:collapse;margin:16px 0}}
th,td{{border:1px solid #d1d5db;padding:8px 12px;text-align:center}}
thead th{{background:#f3f4f6}}
.pass{{background:#dcfce7;color:#166534;font-weight:bold}}
.fail{{background:#fee2e2;color:#991b1b;font-weight:bold}}
.na{{background:#f3f4f6;color:#6b7280}}
.limits{{border:2px solid #374151;padding:12px;margin:16px 0;background:#f9fafb}}
</style>
</head>
<body>
<h1>QNX Latency Gate</h1>
<p>Deadline: <strong>{deadline} ms</strong>; statistic: <strong>{stat}</strong></p>
<table>
<thead><tr>{headers}</tr></thead>
<tbody>{rows}</tbody>
</table>
<h2>Breaking loads</h2>
<ul>{breaking}</ul>
<h2>p95 latency vs load</h2>
{chart}
{diagnosis_section}
<h2>Limits</h2>
<div class="limits">Measured on QEMU (TCG), not real hardware. The inject trigger is a deliberately constructed worst case. max values are unreliable because of emulator stalls. Each point pools 3 runs x 100 iterations. The lock result is based on inject mode only. Load 0 inversion counts are not meaningful.</div>
</body>
</html>
""".format(
        deadline=format_ms(deadline),
        stat=selected_stat,
        headers="".join(
            "<th>{}</th>".format(html.escape(header))
            for header in table_headers
        ),
        rows="".join(table_rows),
        breaking="".join(breaking_items),
        chart=svg_line_chart(designs, loads, stats, deadline),
        diagnosis_section=diagnosis_section,
    )
    Path(path_text).write_text(document, encoding="utf-8")


def build_argument_parser():
    parser = argparse.ArgumentParser(
        description="Check pooled QNX latency samples against a deadline."
    )
    parser.add_argument("files", nargs="+", metavar="FILE.csv")
    parser.add_argument("--deadline-ms", required=True, type=float)
    parser.add_argument("--stat", choices=("p95", "median", "max"), default="p95")
    parser.add_argument(
        "--design",
        choices=("sem", "cv", "msg_fixed", "msg", "lock", "all"),
        default="all",
    )
    parser.add_argument("--html")
    return parser


def main():
    parser = build_argument_parser()
    arguments = parser.parse_args()
    try:
        pooled, diagnosis_counts, has_diagnosis_column = parse_csv(arguments.files)
        stats = compute_stats(pooled)
    except (OSError, ValueError) as error:
        print("Error: {}".format(error), file=sys.stderr)
        return 2

    if arguments.design == "all":
        present_modes = {mode for mode, _load in stats}
        designs = [design for design in DESIGNS if design in present_modes]
    else:
        designs = [arguments.design]

    loads = sorted(
        {
            load
            for mode, load in stats
            if mode in designs
        }
    )
    all_pass = print_table(
        designs, loads, stats, arguments.deadline_ms, arguments.stat
    )
    timer_names = {"timer1.csv", "timer2.csv", "timer3.csv"}
    supplied_names = {Path(path).name for path in arguments.files}
    if timer_names.issubset(supplied_names):
        print_timer_msg_fixed_diagnostic(arguments.files)
    diagnosis = None
    if has_diagnosis_column:
        diagnosis = diagnosis_lines(
            designs, stats, diagnosis_counts, arguments.deadline_ms, arguments.stat
        )
        print()
        print("Diagnosis")
        for line in diagnosis:
            print(line)
    if arguments.html:
        try:
            write_html(
                arguments.html,
                designs,
                loads,
                stats,
                arguments.deadline_ms,
                arguments.stat,
                diagnosis,
            )
        except OSError as error:
            print("Error: cannot write HTML: {}".format(error), file=sys.stderr)
            return 2
    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
