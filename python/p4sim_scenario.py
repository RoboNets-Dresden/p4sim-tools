#!/usr/bin/env python3
# Copyright (c) 2026 TU Dresden
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
"""Check, convert and run P4sim scenario files (doc/scenario.md), and sweeps of
them (doc/sweep.md).

  p4sim_scenario.py check FILE...          check files against the schema
  p4sim_scenario.py convert FILE [-o OUT]  write a file as JSON, for the runner
  p4sim_scenario.py run FILE [options]     run a file with the runner p4sim-scenario
  p4sim_scenario.py sweep FILE [options]   run a scenario with each combination of values

FILE is YAML or JSON. Reading YAML needs PyYAML. The check against the schema
needs jsonschema and is left out without it; the runner checks each file itself.
"""

import argparse
import concurrent.futures
import copy
import csv
import itertools
import json
import math
import os
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

HERE = Path(os.path.abspath(__file__)).parent
SCHEMA = HERE.parent / "schema" / "scenario-v0.schema.json"


class ScenarioError(Exception):
    """A mistake in a scenario file"""


def _yaml_loader():
    """A safe YAML loader with the scalars of YAML 1.2: "12:34:56:78:9a:bc" stays a
    string, as a MAC address must, "010" is ten, only true and false are booleans,
    and "2026-12-15" is a string; a key twice in a mapping is a mistake"""
    import yaml

    class Loader(yaml.SafeLoader):
        pass

    dropped = {
        "tag:yaml.org,2002:bool",
        "tag:yaml.org,2002:int",
        "tag:yaml.org,2002:float",
        "tag:yaml.org,2002:timestamp",
    }
    Loader.yaml_implicit_resolvers = {
        first: [(tag, regexp) for tag, regexp in resolvers if tag not in dropped]
        for first, resolvers in yaml.SafeLoader.yaml_implicit_resolvers.items()
    }
    Loader.add_implicit_resolver(
        "tag:yaml.org,2002:bool",
        re.compile(r"^(?:true|True|TRUE|false|False|FALSE)$"),
        list("tTfF"),
    )
    Loader.add_implicit_resolver(
        "tag:yaml.org,2002:int",
        re.compile(r"^(?:[-+]?[0-9]+|0x[0-9a-fA-F]+|0o[0-7]+)$"),
        list("-+0123456789"),
    )
    Loader.add_implicit_resolver(
        "tag:yaml.org,2002:float",
        re.compile(
            r"^(?:[-+]?(?:\.[0-9]+|[0-9]+\.[0-9]*)(?:[eE][-+]?[0-9]+)?"
            r"|[-+]?[0-9]+[eE][-+]?[0-9]+)$"
        ),
        list("-+.0123456789"),
    )

    def construct_bool(loader, node):
        return loader.construct_scalar(node).lower() == "true"

    def construct_int(loader, node):
        text = loader.construct_scalar(node)
        if text.startswith("0x"):
            return int(text[2:], 16)
        if text.startswith("0o"):
            return int(text[2:], 8)
        return int(text, 10)

    def construct_mapping(loader, node):
        loader.flatten_mapping(node)
        mapping = {}
        for key_node, value_node in node.value:
            key = loader.construct_object(key_node, deep=True)
            if key in mapping:
                raise yaml.constructor.ConstructorError(
                    None, None, f"the key {key!r} is in this mapping twice", key_node.start_mark
                )
            mapping[key] = loader.construct_object(value_node, deep=True)
        return mapping

    Loader.add_constructor("tag:yaml.org,2002:bool", construct_bool)
    Loader.add_constructor("tag:yaml.org,2002:int", construct_int)
    Loader.add_constructor(yaml.resolver.BaseResolver.DEFAULT_MAPPING_TAG, construct_mapping)
    return Loader


def _no_duplicates(pairs):
    mapping = {}
    for key, value in pairs:
        if key in mapping:
            raise ScenarioError(f"the key {key!r} is in a mapping twice")
        mapping[key] = value
    return mapping


def load(path):
    """The scenario in a YAML or JSON file, as Python values"""
    path = Path(path)
    try:
        text = path.read_text(encoding="utf-8")
    except OSError as error:
        raise ScenarioError(f"{path}: cannot read it: {error.strerror}") from None
    if path.suffix == ".json":
        try:
            return json.loads(text, object_pairs_hook=_no_duplicates)
        except (json.JSONDecodeError, ScenarioError) as error:
            raise ScenarioError(f"{path}: not valid JSON: {error}") from None
    try:
        import yaml
    except ImportError:
        raise ScenarioError(f"{path}: reading YAML needs PyYAML (pip install pyyaml)") from None
    try:
        return yaml.load(text, Loader=_yaml_loader())
    except yaml.YAMLError as error:
        raise ScenarioError(f"{path}: {error}") from None


def _where(path):
    """A place in the scenario, as the runner names it: links[2].to"""
    text = ""
    for part in path:
        if isinstance(part, int):
            text += f"[{part}]"
        else:
            text += f".{part}" if text else str(part)
    return text


def check(scenario, path="scenario"):
    """Check a scenario against the JSON Schema. Returns False if jsonschema is
    missing, raises ScenarioError for the first mistake."""
    try:
        import jsonschema
    except ImportError:
        return False
    schema = json.loads(SCHEMA.read_text(encoding="utf-8"))
    errors = list(jsonschema.Draft202012Validator(schema).iter_errors(scenario))
    if errors:
        error = jsonschema.exceptions.best_match(errors)
        where = _where(error.absolute_path)
        raise ScenarioError(f"{path}: {where + ': ' if where else ''}{error.message}")
    return True


def to_json(scenario):
    """The scenario as the JSON text that the runner reads"""
    return json.dumps(scenario, indent=2) + "\n"


def find_ns3(given=None):
    """The folder of ns-3: --ns3, NS3_DIR, or the ns-3 that this repository is in
    (contrib/p4sim-tools/python/)"""
    candidates = [given] if given else [os.environ.get("NS3_DIR"), HERE.parent.parent.parent]
    for candidate in candidates:
        if candidate and (Path(candidate) / "ns3").is_file():
            return Path(candidate).resolve()
    raise ScenarioError("cannot find ns-3: give --ns3 <folder of ns-3> or set NS3_DIR")


# The line that ./ns3 run adds when the program it runs fails
_NS3_FAILED = re.compile(r"^Command '.*' returned non-zero exit status")


def _relay(source, target, temporary, given):
    """Pass the lines of the runner on as they come, with the scenario file given
    in place of the temporary JSON that the runner reads, and without the line of
    ns3, whose command names that JSON and whose exit status the tool gives"""
    for line in source:
        text = line.decode("utf-8", errors="replace")
        if not _NS3_FAILED.match(text):
            target.write(text.replace(temporary, given))
            target.flush()


def _run_runner(command, ns3_dir, temporary, given):
    """Run the runner through ns3 and pass its output on (_relay); returns its exit
    status, 130 after Ctrl-C, and 141 when the reader of the output went away. The
    runner runs in a session of its own, which the tool stops, as in sweeps."""
    with subprocess.Popen(command, cwd=ns3_dir, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          start_new_session=hasattr(os, "killpg")) as process:
        errors = threading.Thread(target=_relay,
                                  args=(process.stderr, sys.stderr, temporary, given))
        errors.start()
        try:
            _relay(process.stdout, sys.stdout, temporary, given)
            return process.wait()
        except BaseException as error:
            # Ctrl-C, a reader that went away, or a mistake of the tool: the
            # runner stops
            try:
                if hasattr(os, "killpg"):
                    os.killpg(process.pid, signal.SIGTERM)
                else:
                    process.terminate()
            except OSError:
                pass
            process.wait()
            if isinstance(error, KeyboardInterrupt):
                return 130
            if not isinstance(error, BrokenPipeError):
                raise
            # As after head: write nothing more, and end as on SIGPIPE
            os.dup2(os.open(os.devnull, os.O_WRONLY), sys.stdout.fileno())
            return 141
        finally:
            errors.join()


def run(path, ns3=None, out=None, build=True):
    """Run a scenario file with the runner of ns-3; returns its exit status: 0 when
    the scenario ran, 3 when it ran and a check of its key expect does not hold"""
    scenario = load(path)
    check(scenario, path)
    ns3_dir = find_ns3(ns3)
    if build and subprocess.call([str(ns3_dir / "ns3"), "build", "p4sim-scenario"],
                                 cwd=ns3_dir) != 0:
        raise ScenarioError("the build of ns-3 failed")
    with tempfile.TemporaryDirectory(prefix="p4sim-scenario-") as tmp:
        json_path = Path(tmp) / "scenario.json"
        json_path.write_text(to_json(scenario), encoding="utf-8")
        args = [f"--file={json_path}", f"--base={Path(path).resolve().parent}"]
        if out:
            args.append(f"--out={Path(out).resolve()}")
        command = [str(ns3_dir / "ns3"), "run", "--no-build", "--cwd", os.getcwd(),
                   "p4sim-scenario " + " ".join(map(shlex.quote, args))]
        status = _run_runner(command, ns3_dir, str(json_path), str(path))
    # 3: the scenario ran, and a check of its key expect does not hold
    if status in (0, 3) and isinstance(scenario, dict) and Path(path).suffix != ".json":
        # Keep the file as written next to scenario.json, the file as run
        output = scenario.get("output") if isinstance(scenario.get("output"), dict) else {}
        results = Path(out or output.get("dir") or f"p4sim-results/{scenario.get('name', 'scenario')}")
        if results.is_dir():
            shutil.copyfile(path, results / ("scenario" + Path(path).suffix))
    return status


# Sweeps (doc/sweep.md)

SWEEP_KEYS = ("scenario", "set", "vary", "summary", "jobs", "out")
# The columns of sweep.csv before and after the values of vary
SWEEP_COLUMNS = ("dir", "status", "wall_time_s")
STATISTICS = "min, max, mean, median, sum or a percentile such as p99"
_PLACE_PART = r"[A-Za-z_][A-Za-z0-9_-]*(?:\[[0-9]+\])*"
_PLACE = re.compile(rf"^{_PLACE_PART}(?:\.{_PLACE_PART})*$")
_PERCENTILE = re.compile(r"^p([0-9]+(?:\.[0-9]+)?)$")
_NAME = re.compile(r"^[A-Za-z_][A-Za-z0-9_.-]*$")


def _kind(value):
    """What a value is, for the messages, as the runner says it"""
    if value is None:
        return "nothing (null)"
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (int, float)):
        return "a number"
    if isinstance(value, str):
        return json.dumps(value)
    if isinstance(value, list):
        return "a list"
    if isinstance(value, dict):
        return "a mapping"
    return "a value"


def _place(text):
    """The keys and indexes of a place in a scenario such as workloads[0].load, or
    None if it is not one"""
    if not isinstance(text, str) or not _PLACE.match(text):
        return None
    parts = []
    for part in text.split("."):
        name, *indexes = part.split("[")
        parts.append(name)
        parts += [int(index.rstrip("]")) for index in indexes]
    return parts


def _set_place(scenario, parts, value):
    """Gives a place in the scenario a value; makes the mappings on the way that
    are missing, but no item of a list"""
    node = scenario
    for i, part in enumerate(parts):
        here = _where(parts[:i]) or "the scenario"
        last = i == len(parts) - 1
        if isinstance(part, int):
            if not isinstance(node, list):
                raise ScenarioError(f"{here} is {_kind(node)}, not a list")
            if part >= len(node):
                items = f"{len(node)} item" + ("" if len(node) == 1 else "s")
                raise ScenarioError(f"{here} has {items}, no [{part}]")
        elif not isinstance(node, dict):
            raise ScenarioError(f"{here} is {_kind(node)}, not a mapping")
        elif not last and part not in node:
            if isinstance(parts[i + 1], int):
                raise ScenarioError(f"the scenario has no {_where(parts[:i + 1])}")
            node[part] = {}
        if last:
            node[part] = copy.deepcopy(value)
        else:
            node = node[part]


def result_columns():
    """The columns of each results file, as the schema has them for expect"""
    expect = json.loads(SCHEMA.read_text(encoding="utf-8"))["$defs"]["expect"]
    return {
        rule["if"]["properties"]["in"]["const"]:
            rule["then"]["properties"]["where"]["propertyNames"]["enum"]
        for rule in expect["allOf"]
    }


def _summary_item(item, columns, where):
    """A summary value of a sweep, checked: {in, where, column, statistic}; column
    and statistic are None for the number of rows"""
    if not isinstance(item, dict):
        raise ScenarioError(f"{where}: expected a mapping such as {{in: fct, slowdown: p99}}, "
                            f"got {_kind(item)}")
    files = ", ".join(columns)
    if "in" not in item:
        raise ScenarioError(f"{where}: give in, the results file: {files}")
    if item["in"] not in columns:
        raise ScenarioError(f"{where}.in: expected one of {files}, got {_kind(item['in'])}")
    file = item["in"]
    known = columns[file]

    def column_of(column, at):
        if column not in known:
            raise ScenarioError(f"{at}: {file}.csv has no column {column} "
                                f"(its columns: {', '.join(known)})")

    select = item.get("where", {})
    if "where" in item and (not isinstance(select, dict) or not select):
        raise ScenarioError(f"{where}.where: expected a mapping of columns and their values, "
                            f"got {_kind(select)}")
    for column, value in select.items():
        at = f"{where}.where.{column}"
        column_of(column, at)
        if isinstance(value, dict):
            if not value or set(value) - {"min", "max"} or not all(
                    isinstance(end, (int, float)) and not isinstance(end, bool)
                    for end in value.values()):
                raise ScenarioError(f"{at}: expected a range {{min: ..., max: ...}} of numbers "
                                    f"with one or both ends")
        elif isinstance(value, bool) or not isinstance(value, (int, float, str)):
            raise ScenarioError(f"{at}: expected a number, a text or {{min, max}}, "
                                f"got {_kind(value)}")

    rest = [key for key in item if key not in ("in", "where")]
    if len(rest) > 1:
        raise ScenarioError(f"{where}: give one column and its statistic, such as slowdown: "
                            f"p99, or none for the number of rows; got {', '.join(rest)}")
    if not rest:
        return {"in": file, "where": select, "column": None, "statistic": None}
    column = rest[0]
    statistic = item[column]
    column_of(column, f"{where}.{column}")
    percentile = _PERCENTILE.match(statistic) if isinstance(statistic, str) else None
    if not (statistic in ("min", "max", "mean", "median", "sum")
            or (percentile and 0 < float(percentile.group(1)) < 100)):
        raise ScenarioError(f"{where}.{column}: give {STATISTICS} (above 0 and below 100), "
                            f"got {_kind(statistic)}")
    return {"in": file, "where": select, "column": column, "statistic": statistic}


def load_sweep(path):
    """The sweep in a YAML or JSON file, checked, with its scenario; the places of
    set and vary as lists of keys and indexes"""
    data = load(path)
    if not isinstance(data, dict):
        raise ScenarioError(f"{path}: expected a mapping with scenario and vary, got {_kind(data)}")
    for key in data:
        if key not in SWEEP_KEYS:
            raise ScenarioError(f"{path}: {key}: not a key of a sweep "
                                f"(its keys: {', '.join(SWEEP_KEYS)})")
    for key in ("scenario", "vary"):
        if key not in data:
            raise ScenarioError(f"{path}: give {key}" + (
                ", the scenario file" if key == "scenario" else
                ", the places in the scenario and their values"))
    if not isinstance(data["scenario"], str) or not data["scenario"]:
        raise ScenarioError(f"{path}: scenario: expected the path of a scenario file, "
                            f"got {_kind(data['scenario'])}")
    scenario_path = Path(os.path.normpath(Path(path).parent / data["scenario"]))
    scenario = load(scenario_path)
    if not isinstance(scenario, dict):
        raise ScenarioError(f"{scenario_path}: expected a mapping, got {_kind(scenario)}")

    def places(key, values_are_lists):
        given = data.get(key, {})
        if not isinstance(given, dict) or (key == "vary" and not given):
            raise ScenarioError(f"{path}: {key}: expected a mapping of places in the scenario, "
                                f"such as workloads[0].load, and their values, got {_kind(given)}")
        result = []
        for text, values in given.items():
            parts = _place(text)
            if parts is None:
                raise ScenarioError(f"{path}: {key}: {text}: not a place in the scenario such as "
                                    f"tcp.congestion or workloads[0].load")
            if values_are_lists and (not isinstance(values, list) or not values):
                raise ScenarioError(f"{path}: {key}: {text}: expected a list of one or more "
                                    f"values, got {_kind(values)}")
            for other, other_parts in result:
                if other_parts == parts[:len(other_parts)] or parts == other_parts[:len(parts)]:
                    inner, outer = (text, other) if len(parts) > len(other_parts) else (other, text)
                    raise ScenarioError(f"{path}: {key}: {inner} is inside {outer}")
            result.append((text, parts))
        return [(text, parts, given[text]) for text, parts in result]

    fixed = places("set", False)
    vary = places("vary", True)
    for text, parts, _ in vary:
        for other, other_parts, _ in fixed:
            if parts == other_parts[:len(parts)]:
                raise ScenarioError(f"{path}: vary: {text} would replace set: {other}")

    # The places exist, or can be made, in the scenario
    trial = copy.deepcopy(scenario)
    for key, entries in (("set", fixed), ("vary", vary)):
        for text, parts, value in entries:
            try:
                _set_place(trial, parts, value[0] if key == "vary" else value)
            except ScenarioError as error:
                raise ScenarioError(f"{path}: {key}: {text}: {error}") from None

    columns = result_columns()
    summary = data.get("summary", {})
    if not isinstance(summary, dict):
        raise ScenarioError(f"{path}: summary: expected a mapping of names and values such as "
                            f"slowdown_p99: {{in: fct, slowdown: p99}}, got {_kind(summary)}")
    taken = set(SWEEP_COLUMNS) | {text for text, _, _ in vary}
    items = {}
    for name, item in summary.items():
        if not isinstance(name, str) or not _NAME.match(name):
            raise ScenarioError(f"{path}: summary: {name}: a name has a letter, then letters, "
                                f"digits, _, . and -")
        if name in taken:
            raise ScenarioError(f"{path}: summary: {name}: sweep.csv has a column {name} already")
        items[name] = _summary_item(item, columns, f"{path}: summary.{name}")

    jobs = data.get("jobs", 1)
    if isinstance(jobs, bool) or not isinstance(jobs, int) or jobs < 1:
        raise ScenarioError(f"{path}: jobs: expected the number of runs at the same time, "
                            f"1 or more, got {_kind(jobs)}")
    out = data.get("out", f"p4sim-results/{Path(path).stem}")
    if not isinstance(out, str) or not out:
        raise ScenarioError(f"{path}: out: expected the folder of the results, got {_kind(out)}")
    return {"path": Path(path), "scenario_path": scenario_path, "scenario": scenario,
            "set": fixed, "vary": vary, "summary": items, "jobs": jobs, "out": out}


def sweep_runs(sweep):
    """The runs of a sweep: (number, the values of vary, the scenario), the last
    place of vary changing fastest"""
    lists = [values for _, _, values in sweep["vary"]]
    for number, values in enumerate(itertools.product(*lists)):
        scenario = copy.deepcopy(sweep["scenario"])
        for _, parts, value in sweep["set"]:
            _set_place(scenario, parts, value)
        for (_, parts, _), value in zip(sweep["vary"], values):
            _set_place(scenario, parts, value)
        yield number, values, scenario


def _number(cell):
    """The number in a cell of a results file, if it is one"""
    if not cell:
        return None
    try:
        return float(cell)
    except ValueError:
        return None


def _matches(value, cell):
    """Whether a cell has a value of where, as in expect: a text, a number, a range"""
    if isinstance(value, str):
        return cell == value
    number = _number(cell)
    if number is None:
        return False
    if isinstance(value, dict):
        return value.get("min", number) <= number <= value.get("max", number)
    return number == value


def _statistic(numbers, name):
    """A statistic of numbers as expect computes it: percentiles by nearest rank"""
    if name == "min":
        return min(numbers)
    if name == "max":
        return max(numbers)
    if name in ("sum", "mean"):
        total = 0.0
        for number in numbers:
            total += number
        return total / len(numbers) if name == "mean" else total
    percentile = 50 if name == "median" else float(name[1:])
    numbers = sorted(numbers)
    rank = math.ceil(percentile / 100 * len(numbers))
    return numbers[min(max(rank - 1, 0), len(numbers) - 1)]


def _text(value):
    """A value of vary as a cell of sweep.csv"""
    if value is None:
        return ""
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, float):
        if math.isfinite(value) and value == int(value) and abs(value) < 2**53:
            return str(int(value))
        return repr(value)
    if isinstance(value, (dict, list)):
        return json.dumps(value, separators=(",", ":"))
    return str(value)


def _amount(number):
    """A statistic as a cell of sweep.csv, with up to six decimals"""
    return _text(round(number, 6))


def summarize(folder, summary):
    """The values of a summary from the results in a folder: {name: text}, and the
    files that are missing. A value is empty when no row has a number for it."""
    values = {}
    missing = []
    for file in dict.fromkeys(item["in"] for item in summary.values()):
        items = {name: item for name, item in summary.items() if item["in"] == file}
        rows = {name: 0 for name in items}
        numbers = {name: [] for name in items}
        try:
            with (Path(folder) / f"{file}.csv").open(newline="", encoding="utf-8") as table:
                reader = csv.reader(table)
                header = next(reader, [])
                at = {column: i for i, column in enumerate(header)}
                # For each item: (index of a column, its value in where), and the index
                # of its column; len(header) for a column the file lacks, an empty cell
                plans = [(name, [(at.get(column, len(header)), value)
                                 for column, value in item["where"].items()],
                          at.get(item["column"], len(header)) if item["column"] else None)
                         for name, item in items.items()]
                for row in reader:
                    row += [""] * (len(header) + 1 - len(row))
                    for name, select, column in plans:
                        if all(_matches(value, row[i]) for i, value in select):
                            rows[name] += 1
                            if column is not None:
                                number = _number(row[column])
                                if number is not None:
                                    numbers[name].append(number)
        except FileNotFoundError:
            missing.append(f"{file}.csv")
            values.update({name: "" for name in items})
            continue
        for name, item in items.items():
            if item["column"] is None:
                values[name] = str(rows[name])
            elif numbers[name]:
                values[name] = _amount(_statistic(numbers[name], item["statistic"]))
            else:
                values[name] = ""
    return values, missing


def _write_csv(path, header, rows):
    """Writes a CSV file whole, by a rename, so that a reader sees it whole"""
    part = Path(str(path) + ".part")
    with part.open("w", newline="", encoding="utf-8") as table:
        writer = csv.writer(table, lineterminator="\n")
        writer.writerow(header)
        writer.writerows(rows)
    os.replace(part, path)


def run_sweep(path, ns3=None, out=None, jobs=None, build=True, dry_run=False):
    """Runs a scenario with each combination of the values of a sweep, and writes
    sweep.csv; returns 0 when each run ran and its checks hold, 3 when each ran and
    a check does not hold in some, 1 when a run failed"""
    sweep = load_sweep(path)
    runs = list(sweep_runs(sweep))
    width = max(3, len(str(len(runs) - 1)))
    places = [text for text, _, _ in sweep["vary"]]

    def name_of(number):
        return f"runs/{number:0{width}}"

    def describe(values):
        return " ".join(f"{place}={_text(value)}" for place, value in zip(places, values))

    for number, values, scenario in runs:
        check(scenario, f"{path}: {name_of(number)} ({describe(values)})")
    jobs = jobs or sweep["jobs"]
    out = Path(out or sweep["out"])
    count = f"{len(runs)} run" + ("" if len(runs) == 1 else "s")
    print(f"sweep {sweep['path'].stem}: {count} of {sweep['scenario_path']}, "
          f"{jobs} at a time, results in {out}", flush=True)
    if dry_run:
        for number, values, _ in runs:
            print(f"  {name_of(number)}  {describe(values)}")
        return 0

    ns3_dir = find_ns3(ns3)
    if build and subprocess.call([str(ns3_dir / "ns3"), "build", "p4sim-scenario"],
                                 cwd=ns3_dir) != 0:
        raise ScenarioError("the build of ns-3 failed")
    try:
        out.mkdir(parents=True, exist_ok=True)
        # The results of an earlier sweep into this folder go
        if (out / "runs").exists():
            shutil.rmtree(out / "runs")
        (out / "sweep.csv").unlink(missing_ok=True)
    except OSError as error:
        raise ScenarioError(f"{out}: cannot make it the folder of the results: {error}") from None
    shutil.copyfile(path, out / ("sweep" + Path(path).suffix))
    shutil.copyfile(sweep["scenario_path"], out / ("scenario" + sweep["scenario_path"].suffix))

    header = ["dir"] + places + ["status", "wall_time_s"] + list(sweep["summary"])
    rows = {}
    missing = {}
    stopping = threading.Event()
    running = set()
    lock = threading.Lock()

    def one(number, scenario):
        if stopping.is_set():
            return None
        folder = (out / name_of(number)).resolve()
        folder.mkdir(parents=True, exist_ok=True)
        # The scenario of the run, which the runner writes again as it ran
        json_path = folder / "scenario.json"
        json_path.write_text(to_json(scenario), encoding="utf-8")
        args = [f"--file={json_path}", f"--base={sweep['scenario_path'].resolve().parent}",
                f"--out={folder}"]
        command = [str(ns3_dir / "ns3"), "run", "--no-build", "--cwd", os.getcwd(),
                   "p4sim-scenario " + " ".join(map(shlex.quote, args))]
        with lock:
            if stopping.is_set():
                return None
            start = time.monotonic()
            with (folder / "run.log").open("w", encoding="utf-8") as log:
                try:
                    process = subprocess.Popen(command, cwd=ns3_dir, stdout=log,
                                               stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL,
                                               start_new_session=True)
                except OSError as error:
                    log.write(f"p4sim_scenario.py: cannot run {command[0]}: {error}\n")
                    return 127, 0.0
            running.add(process)
        status = process.wait()
        with lock:
            running.discard(process)
        return status, time.monotonic() - start

    statuses = {}
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = {pool.submit(one, number, scenario): (number, values)
                   for number, values, scenario in runs}
        try:
            for future in concurrent.futures.as_completed(futures):
                number, values = futures[future]
                result = future.result()
                if result is None:
                    continue
                status, seconds = result
                statuses[number] = status
                folder = out / name_of(number)
                said = {0: "ok", 3: "checks do not hold"}.get(status, "failed")
                summary = {name: "" for name in sweep["summary"]}
                note = ""
                if status in (0, 3):
                    summary, files = summarize(folder, sweep["summary"])
                    new = [file for file in files if file not in missing]
                    for file in files:
                        missing[file] = missing.get(file, 0) + 1
                    if new:
                        note = f" (no {', '.join(new)} for the summary)"
                rows[number] = [name_of(number)] + [_text(value) for value in values] + \
                    [said, f"{seconds:.1f}"] + [summary[name] for name in sweep["summary"]]
                _write_csv(out / "sweep.csv", header, [rows[n] for n in sorted(rows)])
                print(f"  {name_of(number)}  {describe(values)}  {said}  {seconds:.1f} s{note}",
                      flush=True)
                if said == "failed":
                    # The end of the log, without the exit status that ns3 adds
                    log = (folder / "run.log").read_text(encoding="utf-8", errors="replace")
                    lines = [line for line in log.strip().splitlines()
                             if not _NS3_FAILED.match(line)]
                    for line in lines[-3:]:
                        print(f"      {line}")
        except BaseException as error:
            # Ctrl-C, or a mistake of the tool: no run starts, and the running ones stop
            stopping.set()
            with lock:
                for process in running:
                    try:
                        if hasattr(os, "killpg"):
                            os.killpg(process.pid, signal.SIGTERM)
                        else:
                            process.terminate()
                    except OSError:
                        pass
            pool.shutdown(wait=True, cancel_futures=True)
            if not isinstance(error, KeyboardInterrupt):
                raise
            print(f"sweep.csv: interrupted after {len(rows)} of {len(runs)} runs", file=sys.stderr)
            return 130

    ok = sum(1 for status in statuses.values() if status == 0)
    unchecked = sum(1 for status in statuses.values() if status == 3)
    failed = len(statuses) - ok - unchecked
    parts = [f"{ok} ok"]
    if unchecked:
        parts.append(f"{unchecked} with checks that do not hold")
    if failed:
        parts.append(f"{failed} failed (see run.log in their folders)")
    print(f"{out / 'sweep.csv'}: {count}: {', '.join(parts)}")
    for file, times in missing.items():
        print(f"  {file} is missing in {times} of the runs: its summary values are empty")
    return 1 if failed else 3 if unchecked else 0


def main(argv=None):
    parser = argparse.ArgumentParser(
        prog="p4sim_scenario.py",
        description="Check, convert and run P4sim scenario files (doc/scenario.md).",
    )
    commands = parser.add_subparsers(dest="command", required=True)
    check_parser = commands.add_parser("check", help="check files against the schema")
    check_parser.add_argument("files", nargs="+", metavar="FILE")
    convert_parser = commands.add_parser("convert", help="write a file as JSON for the runner")
    convert_parser.add_argument("file", metavar="FILE")
    convert_parser.add_argument("-o", "--output", metavar="OUT", help="the JSON file (default: stdout)")
    run_parser = commands.add_parser("run", help="run a file with the runner p4sim-scenario")
    run_parser.add_argument("file", metavar="FILE")
    run_parser.add_argument("--ns3", metavar="DIR", help="the folder of ns-3 (default: NS3_DIR, "
                            "or the ns-3 that contains this repository)")
    run_parser.add_argument("--out", metavar="DIR", help="the folder of the results "
                            "(default: output.dir of the file)")
    run_parser.add_argument("--no-build", action="store_true",
                            help="do not build ns-3 before the run")
    sweep_parser = commands.add_parser("sweep", help="run a scenario with each combination of "
                                       "values (doc/sweep.md)")
    sweep_parser.add_argument("file", metavar="FILE")
    sweep_parser.add_argument("--ns3", metavar="DIR", help="the folder of ns-3 (default: NS3_DIR, "
                              "or the ns-3 that contains this repository)")
    sweep_parser.add_argument("--out", metavar="DIR", help="the folder of the results "
                              "(default: out of the file)")
    sweep_parser.add_argument("--jobs", "-j", metavar="N", type=int,
                              help="runs at the same time (default: jobs of the file)")
    sweep_parser.add_argument("--no-build", action="store_true",
                              help="do not build ns-3 before the runs")
    sweep_parser.add_argument("--dry-run", action="store_true",
                              help="check the runs and list them, without running them")
    args = parser.parse_args(argv)

    try:
        if args.command == "check":
            for path in args.files:
                with_schema = check(load(path), path)
                print(f"{path}: valid" + ("" if with_schema else
                      " YAML (install jsonschema to check it against the schema)"))
            return 0
        if args.command == "convert":
            scenario = load(args.file)
            check(scenario, args.file)
            text = to_json(scenario)
            if args.output:
                Path(args.output).write_text(text, encoding="utf-8")
            else:
                sys.stdout.write(text)
            return 0
        if args.command == "sweep":
            if args.jobs is not None and args.jobs < 1:
                raise ScenarioError("--jobs: expected 1 or more")
            return run_sweep(args.file, args.ns3, args.out, args.jobs, not args.no_build,
                             args.dry_run)
        return run(args.file, args.ns3, args.out, not args.no_build)
    except ScenarioError as error:
        print(f"p4sim_scenario.py: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
