#!/usr/bin/env python3
# Copyright (c) 2026 TU Dresden
#
# SPDX-License-Identifier: Apache-2.0
#
# Authors: Mingyu Ma <mingyu.ma@tu-dresden.de>
"""Check, convert and run P4sim scenario files (doc/scenario.md).

  p4sim_scenario.py check FILE...          check files against the schema
  p4sim_scenario.py convert FILE [-o OUT]  write a file as JSON, for the runner
  p4sim_scenario.py run FILE [options]     run a file with the runner p4sim-scenario

FILE is YAML or JSON. Reading YAML needs PyYAML. The check against the schema
needs jsonschema and is left out without it; the runner checks each file itself.
"""

import argparse
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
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


def run(path, ns3=None, out=None, build=True):
    """Run a scenario file with the runner of ns-3; returns its exit status: 0 when
    the scenario ran, 3 when it ran and a check of its key expect does not hold"""
    scenario = load(path)
    check(scenario, path)
    ns3_dir = find_ns3(ns3)
    with tempfile.TemporaryDirectory(prefix="p4sim-scenario-") as tmp:
        json_path = Path(tmp) / "scenario.json"
        json_path.write_text(to_json(scenario), encoding="utf-8")
        args = [f"--file={json_path}", f"--base={Path(path).resolve().parent}"]
        if out:
            args.append(f"--out={Path(out).resolve()}")
        command = [str(ns3_dir / "ns3"), "run"]
        if not build:
            command.append("--no-build")
        command += ["--cwd", os.getcwd(), "p4sim-scenario " + " ".join(map(shlex.quote, args))]
        status = subprocess.call(command, cwd=ns3_dir)
    # 3: the scenario ran, and a check of its key expect does not hold
    if status in (0, 3) and isinstance(scenario, dict) and Path(path).suffix != ".json":
        # Keep the file as written next to scenario.json, the file as run
        output = scenario.get("output") if isinstance(scenario.get("output"), dict) else {}
        results = Path(out or output.get("dir") or f"p4sim-results/{scenario.get('name', 'scenario')}")
        if results.is_dir():
            shutil.copyfile(path, results / ("scenario" + Path(path).suffix))
    return status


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
        return run(args.file, args.ns3, args.out, not args.no_build)
    except ScenarioError as error:
        print(f"p4sim_scenario.py: {error}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
