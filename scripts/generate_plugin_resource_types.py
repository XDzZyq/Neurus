"""Derive plugin archive-name metadata from production resource registrations."""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[1]
REGISTRATIONS = (
    "src/asset/registrations/DataRegistration.cpp",
    "src/shader/registrations/ShaderRegistration.cpp",
    "src/scene/registrations/TypeRegistration.cpp",
)
PATTERN = re.compile(r"^\s*NEURUS_REGISTER_RESOURCE_TYPE\(([A-Za-z_][A-Za-z_0-9]*)(?:,|\))", re.M)
OUTPUT = ROOT / "res/plugin/resource_types.json"


def names() -> list[str]:
    found = [f"neurus::{name}" for source in REGISTRATIONS
             for name in PATTERN.findall((ROOT / source).read_text(encoding="utf-8"))]
    if not found or len(found) != len(set(found)):
        raise ValueError("Missing or duplicate production resource registrations")
    return sorted(found)


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--check", action="store_true")
    parser.add_argument("--header", type=Path)
    args = parser.parse_args()
    registered = names()
    data = json.dumps(registered, indent=2) + "\n"
    if args.check:
        if OUTPUT.read_text(encoding="utf-8") != data:
            raise SystemExit("Outdated res/plugin/resource_types.json: regenerate metadata")
    else:
        OUTPUT.write_text(data, encoding="utf-8")
    if args.header:
        args.header.parent.mkdir(parents=True, exist_ok=True)
        entries = ",\n".join(f'    "{name}"' for name in registered)
        args.header.write_text(
            "// Generated from NEURUS_REGISTER_RESOURCE_TYPE; do not edit.\n"
            "#pragma once\n#include <array>\n#include <string_view>\n"
            f"inline constexpr std::array<std::string_view, {len(registered)}> pluginResourceTypes = {{\n"
            f"{entries}\n}};\n", encoding="utf-8")


if __name__ == "__main__":
    main()
