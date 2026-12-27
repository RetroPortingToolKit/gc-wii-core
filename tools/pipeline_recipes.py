# SPDX-License-Identifier: MIT
"""Build native GX's optional, portable first-use recipe seed.

The ABI, row validation and SQLite writer are shared with the format of
gcnllr tools/pipeline_cache.py (2aac6c9664f1ed286746598e163208997a5e4a53).
The renderer consumes only the fixed schema. The player's learned database
and backend-specific device cache always remain separate.
"""
# MIT License
#
# Copyright (c) 2026 Matthew Stanley
#
# Permission is hereby granted, free of charge, to any person obtaining a copy
# of this software and associated documentation files (the "Software"), to deal
# in the Software without restriction, including without limitation the rights
# to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
# copies of the Software, and to permit persons to whom the Software is
# furnished to do so, subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
# FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
# AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
# LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
# OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
# SOFTWARE.
from __future__ import annotations

from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import re
import sqlite3
import struct
import tempfile

SCHEMA = 1
# Aurora's pipeline cache schema 1 (lib/gfx/pipeline_cache.cpp).
DDL = (
    "CREATE TABLE aurora_schema(value INTEGER)",
    "CREATE TABLE pipeline_cache (\n"
    "  type INTEGER NOT NULL,\n"
    "  hash INTEGER NOT NULL,\n"
    "  config_version INTEGER NOT NULL,\n"
    "  config_size INTEGER NOT NULL,\n"
    "  config BLOB NOT NULL,\n"
    "  first_frame_used INTEGER NOT NULL,\n"
    "  PRIMARY KEY (type, hash)\n"
    ")",
    "CREATE INDEX pipeline_cache_load_order_idx\n"
    "  ON pipeline_cache(type, config_version, first_frame_used)",
)
TYPES = {0: "clear", 1: "gx", 2: "rml", 3: "gxcore"}
U32 = 0xFFFFFFFF
ABI_FORMAT = "gcnllr.renderer-recipe-abi"


class CacheError(ValueError):
    pass


def validate_abi(value: dict) -> dict:
    """Validate the complete renderer contract, including disabled types."""
    try:
        if (value["format"] != ABI_FORMAT or value["version"] != 1 or
                value["schema"] != SCHEMA or value["endianness"] != "little"):
            raise ValueError("unsupported renderer recipe ABI")
        types = value["types"]
        if not isinstance(types, list) or len(types) != len(TYPES):
            raise ValueError("renderer recipe ABI must describe every pipeline type")
        found = {}
        for entry in types:
            kind, version, size = (entry[name] for name in ("type", "config_version", "config_size"))
            if (any(type(item) is not int for item in (kind, version, size)) or kind not in TYPES or
                    kind in found or not 0 <= version <= U32 or not 0 <= size <= U32 or
                    ((version == 0 or size == 0) and (version, size) != (0, 0)) or
                    (size != 0 and size < 4)):
                raise ValueError("invalid renderer recipe type")
            found[kind] = {"type": kind, "config_version": version, "config_size": size}
        return {"format": ABI_FORMAT, "version": 1, "schema": SCHEMA, "endianness": "little",
                "types": [found[kind] for kind in TYPES]}
    except (KeyError, TypeError, ValueError) as error:
        raise CacheError(f"invalid renderer recipe ABI: {error}") from error


def validate_rows(path: Path, rows: list[tuple]) -> list[tuple]:
    """Shared validation for observed databases and portable JSON recipes."""
    result, sizes = [], {}
    for kind, key, version, size, config, first in rows:
        if (not all(type(value) is int for value in (kind, key, version, size, first))
                or not isinstance(config, bytes)):
            raise CacheError(f"{path}: row {kind}/{key} has wrong column types")
        if kind not in TYPES or not 0 <= version <= U32 or not 0 <= first <= U32:
            raise CacheError(f"{path}: row {kind}/{key} is out of range")
        # Each configuration starts with its own version, which load requires.
        if size != len(config) or size < 4 or struct.unpack_from("<I", config)[0] != version:
            raise CacheError(f"{path}: row {kind}/{key} configuration does not match its header")
        if sizes.setdefault((kind, version), size) != size:
            raise CacheError(f"{path}: {TYPES[kind]} version {version} has differing configuration sizes")
        result.append((kind, key, version, config, first))
    return result


def validate_recipe_abi(path: Path, rows: list[tuple], abi: dict) -> None:
    for kind, key, version, config, _ in rows:
        expected = abi["types"][kind]
        if (version, len(config)) != (expected["config_version"], expected["config_size"]):
            raise CacheError(f"{path}: {TYPES[kind]}/{key} recipe ABI v{version}/{len(config)} "
                             f"does not match runtime v{expected['config_version']}/{expected['config_size']}; "
                             "re-export recipes with the matching renderer")


def write(path: Path, rows: list[tuple]) -> None:
    """Write rows in load order to a new database, then replace path."""
    path.parent.mkdir(parents=True, exist_ok=True)
    handle, temporary = tempfile.mkstemp(prefix=path.name + ".", suffix=".tmp", dir=path.parent)
    os.close(handle)
    pending = Path(temporary)
    try:
        with closing(sqlite3.connect(pending, isolation_level=None)) as db:
            db.execute("PRAGMA page_size=4096")
            db.execute("PRAGMA journal_mode=DELETE")
            db.execute("BEGIN")
            for statement in DDL:
                db.execute(statement)
            db.execute("INSERT INTO aurora_schema(value) VALUES (?)", (SCHEMA,))
            db.executemany("INSERT INTO pipeline_cache VALUES (?, ?, ?, ?, ?, ?)",
                           [(kind, key, version, len(config), config, first)
                            for kind, key, version, config, first in rows])
            db.execute("COMMIT")
            db.execute("VACUUM")
        pending.replace(path)
    finally:
        pending.unlink(missing_ok=True)


def digest(path: Path) -> str:
    # hashlib.file_digest is Python 3.11+; the build accepts Python 3.10.
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1 << 20), b""):
            value.update(block)
    return value.hexdigest()


def rows_digest(rows: list[tuple]) -> str:
    """Host-independent identity of recipe rows, whatever database holds them."""
    value = hashlib.sha256()
    for kind, key, version, config, first in sorted(rows, key=lambda row: (row[0], row[1])):
        value.update(f"{kind} {key & ((1 << 64) - 1):016x} {version} {first} {config.hex()}\n".encode("ascii"))
    return value.hexdigest()


def compile_seed(source: Path, output: Path, *, target: dict, renderer: Path) -> dict:
    """Validate the build's configured recipe variant, then emit only its rows."""
    raw = source.read_bytes()
    manifest = json.loads(raw)
    if (set(manifest) != {"format", "version", "target", "renderer_recipe_abi",
                          "renderer_recipe_variant", "pipelines"} or
            manifest["format"] != "gcnllr.pipeline-recipes" or manifest["version"] != 1):
        raise CacheError(f"{source}: expected portable pipeline recipes")
    if manifest["target"] != target or type(manifest["target"]["revision"]) is not int:
        raise CacheError(f"{source}: recipe disc identity differs from the build")
    configured = json.loads(renderer.read_text(encoding="utf-8"))
    abi = validate_abi(configured)
    if (manifest["renderer_recipe_variant"] != configured["variant"] or
            manifest["renderer_recipe_abi"] != abi):
        raise CacheError(f"{source}: recipes do not match the configured native renderer")
    entries = manifest["pipelines"]
    if not isinstance(entries, list) or not entries:
        raise CacheError(f"{source}: missing pipeline rows")
    rows = []
    keys = set()
    for entry in entries:
        if set(entry) != {"type", "hash", "config_version", "config", "first_frame_used"}:
            raise CacheError(f"{source}: invalid recipe fields")
        kind = entry["type"]
        key = entry["hash"]
        if (type(kind) is not int or kind not in TYPES or
                not isinstance(key, str) or not re.fullmatch("[0-9a-f]{16}", key)):
            raise CacheError(f"{source}: invalid recipe type or key")
        if (kind, key) in keys:
            raise CacheError(f"{source}: duplicate recipe key")
        keys.add((kind, key))
        size = abi["types"][kind]["config_size"]
        config = entry["config"]
        if (not isinstance(config, str) or size < 4 or len(config) != 2 * size or
                not re.fullmatch("[0-9a-f]+", config)):
            raise CacheError(f"{source}: invalid recipe configuration")
        signed = int.from_bytes(bytes.fromhex(key), "big", signed=True)
        rows.append((kind, signed, entry["config_version"], size,
                     bytes.fromhex(config), entry["first_frame_used"]))
    validated = validate_rows(source, rows)
    validate_recipe_abi(source, validated, abi)
    validated.sort(key=lambda row: (row[0], row[2], row[4], row[1]))
    write(output, validated)
    return {"target": target, "manifest_sha256": hashlib.sha256(raw).hexdigest(),
            "abi": abi, "variant": configured["variant"], "rows": len(validated),
            "rows_sha256": rows_digest(validated), "sha256": digest(output)}
