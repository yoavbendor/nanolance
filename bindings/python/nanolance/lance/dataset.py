# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Yoav Bendor
"""``lance.dataset`` as nanolance implements it: LanceDataset, its scanner, and write_dataset.

The names, signatures, defaults and exception types follow pylance's (Apache-2.0, The Lance Authors),
so code written against ``lance`` runs unchanged on the part of the API listed in
docs/PYLANCE_COMPAT.md. What is not implemented raises ``NotImplementedError`` naming the feature;
nothing is silently ignored when ignoring it would change a result.
"""

from __future__ import annotations

import contextlib
import dataclasses
import itertools
import logging
import os
import re
import threading
import time
import uuid
import warnings
from datetime import datetime, timedelta, timezone
from pathlib import Path
from typing import Any, Dict, Iterable, Iterator, List, Optional, Sequence, Tuple, TypedDict, Union

import numpy as np
import pyarrow as pa
import pyarrow.dataset

from nanolance import _nanolance
from nanolance.lance import _native_log
from nanolance.lance import mem_wal as _mem_wal
from nanolance.lance._errors import NotSupportedError, index_build, native, refuse_object_store_write, unsupported
from nanolance.lance._sql import SqlQueryBuilder
from nanolance.lance.base_path import (_base_data_dir, _DatasetBases, _fragment_targets, _new_base_dicts)
from nanolance.lance._session import Session, note_data_files, note_indexes, note_manifest
from nanolance.lance._transactions import Index, IndexFile, LanceOperation, Transaction
from nanolance.lance.delta import DatasetDelta

LOGGER = logging.getLogger("lance.dataset")
LANCE_COMMIT_MESSAGE_KEY = "__lance_commit_message"

ReaderLike = Any


class AutoCleanupConfig(TypedDict):
    interval: int
    older_than_seconds: int


class Version(TypedDict):
    version: int
    timestamp: datetime
    metadata: Dict[str, str]


_MEMORY_ROOT: Optional[str] = None


def serialize_row_addrs(row_addrs) -> bytes:
    """Row addresses (fragment id in the high 32 bits, row offset in the low 32) as the bytes
    ``row_addr_allowlist`` / ``row_addr_blocklist`` take: Lance's RowAddrTreeMap, a u32 fragment
    count, then per fragment in ascending order a u32 fragment id, a u32 byte size and the portable
    roaring bitmap of its row offsets. Byte-identical to pylance's ``serialize_row_addrs``."""
    import struct

    from nanolance.lance.bitmap import _serialize_roaring

    by_fragment: dict = {}
    for addr in row_addrs:
        addr = int(addr)
        if not 0 <= addr < 1 << 64:
            raise ValueError(f"row address {addr} is out of range")
        by_fragment.setdefault(addr >> 32, set()).add(addr & 0xFFFFFFFF)
    out = bytearray(struct.pack("<I", len(by_fragment)))
    for fragment in sorted(by_fragment):
        body = _serialize_roaring(by_fragment[fragment])
        out += struct.pack("<II", fragment, len(body)) + body
    return bytes(out)


def _memory_root() -> str:
    """Where ``memory://`` datasets live: a directory private to this process, removed at exit --
    what pylance's in-memory object store gives, on the local file system."""
    global _MEMORY_ROOT
    if _MEMORY_ROOT is None:
        import atexit
        import shutil
        import tempfile

        _MEMORY_ROOT = tempfile.mkdtemp(prefix="nanolance-memory-")
        atexit.register(shutil.rmtree, _MEMORY_ROOT, True)
    return _MEMORY_ROOT


def _display_uri(uri, path: str) -> str:
    """The uri as the caller wrote it, which is what Lance's log shows; the local path for a dataset."""
    if isinstance(uri, str):
        return uri
    if isinstance(uri, Path):
        return str(uri)
    return path


def _path_of(uri: Union[str, Path, "LanceDataset"]) -> str:
    if isinstance(uri, LanceDataset):
        return uri.uri
    text = os.fspath(uri)
    if text.startswith("memory://"):
        return os.path.join(_memory_root(), text[len("memory://"):].strip("/") or "_root")
    if text.startswith("file://"):
        text = text[len("file://"):]
    elif text.startswith("s3://"):
        return text  # an object-store dataset: read through nanos3reader, by its uri
    elif "://" in text:
        raise unsupported(f"the storage scheme of {text!r} (local paths only)")
    return os.path.abspath(os.path.expanduser(text))


def _register_storage(uri, storage_options) -> None:
    """The bucket's credentials and endpoint (pylance's storage_options keys) for the native calls that follow
    a write to s3:// given them, as write_dataset and an open do; without them the bucket's options stay."""
    if storage_options is None:
        return
    path = _path_of(uri)
    if path.startswith("s3://"):
        with native():
            _nanolance._set_storage_options(path, {str(k): str(v) for k, v in storage_options.items()})


def _exists(path: str) -> bool:
    if path.startswith("s3://"):
        # One LIST of _versions/. Only "not found" means absent: any other failure (the network, the
        # credentials) is raised, never taken for an empty dataset.
        try:
            with native():
                _nanolance._ds_latest_version(path)
        except (OSError, ValueError) as exc:
            if "was not found" in str(exc):
                return False
            raise
        return True
    return os.path.isdir(os.path.join(path, "_versions")) and any(
        name.endswith(".manifest") for name in os.listdir(os.path.join(path, "_versions"))
    )


class MixedFormatWarning(UserWarning):
    """A write adds format-2.2 data files to a dataset whose data files are all 2.0 or all 2.1. After
    that commit only Lance (pylance) 12 and later can read the dataset. Under
    ``warnings.simplefilter("error", MixedFormatWarning)`` the write raises before it commits."""


_MIXED_CHECK_QUIET = threading.local()  # depth > 0 inside a write already checked (a UDF's per-fragment writes)


@contextlib.contextmanager
def _mixed_check_quiet():
    _MIXED_CHECK_QUIET.depth = getattr(_MIXED_CHECK_QUIET, "depth", 0) + 1
    try:
        yield
    finally:
        _MIXED_CHECK_QUIET.depth -= 1


def _target_file_version(dataset_info: dict) -> str:
    """The data file version nanolance writes into the dataset described by ``dataset_info``. W1n changes
    this to "2.1" for datasets whose files are 2.1; until then every write is 2.2."""
    return "2.2"


def _latest_info(path: str) -> Optional[dict]:
    """The latest version's info of an existing dataset, or None when there is none."""
    if not _exists(path):
        return None
    with native():
        return _nanolance._ds_info(path, None)


def _warn_mixed_format(dataset_info: Optional[dict], uri) -> None:
    """Called before a write's commit (its data files may already be staged; nothing is committed): warns
    once when the write would add the first file of the target version beside the dataset's 2.0 or 2.1
    files. A new dataset, a dataset already mixed and one of a single current version do not warn."""
    if dataset_info is None or getattr(_MIXED_CHECK_QUIET, "depth", 0):
        return
    found = {f"{f['major_version']}.{f['minor_version']}"
             for fragment in dataset_info["fragments"] for f in fragment["files"]}
    if len(found) != 1 or not found <= {"2.0", "2.1"}:
        return
    own = found.pop()
    target = _target_file_version(dataset_info)
    if target == own:
        return
    warnings.warn(
        f"Writing format {target} data files into a format {own} dataset at {uri}. After this commit only "
        f"Lance (pylance) 12 and later can read the dataset; earlier releases refuse it ('Please upgrade "
        f"Lance'). Rewrite the dataset with mode='overwrite' to make it {target} throughout, or use pylance "
        f"to keep writing {own}.", MixedFormatWarning, stacklevel=4)


def _plain_column(expr) -> bool:
    """A projection value that names a column (renamed by its alias), not an SQL expression."""
    return isinstance(expr, str) and expr.isidentifier()


def _has_expressions(columns) -> bool:
    """A {alias: ...} projection that is built per batch: SQL expressions, or a system column under an
    alias (which the scan returns only by its own name)."""
    return isinstance(columns, dict) and any(
        not _plain_column(v) or v in _SYSTEM_COLUMNS for v in columns.values())


def _expression_inputs(columns: dict) -> List[str]:
    """The columns a projection {alias: column | SQL expression} reads, in the order named. A system
    column is in an expression's scope from Lance 15 (`_rowid + 1`); in Lance 12 naming one there is an
    error."""
    names: List[str] = []
    system_in_scope = _nanolance.get_compat() == "lance15"
    for expr in columns.values():
        if _plain_column(expr):
            reads = [expr]
        else:
            # A struct field (`s.x`) reads its top-level column.
            reads = [_path_parts(name)[0] for name in _nanolance._expr_columns(expr)]
            for name in reads:
                if name in _SYSTEM_COLUMNS and not system_in_scope:
                    raise ValueError(f"Invalid user input: Schema error: No field named {name}.")
        names += [n for n in reads if n not in names]
    if not names:
        raise ValueError("Not supported: Scans must request at least one column.  "
                         "Received only dynamic expressions")
    return names


_SCORE_COLUMNS = ("_distance", "_score")


def _evaluate_projection(table: pa.Table, columns: dict, flagged=()) -> pa.Table:
    """The projection {alias: column | SQL expression} of ``table``, in dict order: plain columns as
    they are, each expression evaluated batch by batch by the native engine, typed by its result type.
    ``flagged``: the system columns asked for by flag (with_row_id, with_row_address)."""
    exprs = [(alias, expr) for alias, expr in columns.items() if not _plain_column(expr)]
    plain_sources = {expr for expr in columns.values() if _plain_column(expr)}
    # A system column only an expression reads (Lance 15's `_rowid + 1`) is not returned unless flagged.
    read_only = {n for _, e in exprs for n in _nanolance._expr_columns(e) if n in _SYSTEM_COLUMNS} - set(flagged)
    batches = table.to_batches() or [pa.RecordBatch.from_pylist([], schema=table.schema)]
    out = []
    for batch in batches:
        produced = iter(_nanolance._project_batch(batch, exprs)) if exprs else iter(())
        fields, arrays = [], []
        for alias, expr in columns.items():
            if _plain_column(expr):
                column = batch.column(expr)
                fields.append(pa.field(alias, column.type, batch.schema.field(expr).nullable))
                arrays.append(column)
            else:
                field_capsule, type_capsule, array_capsule = next(produced)
                fields.append(pa.Field._import_from_c_capsule(field_capsule))
                arrays.append(pa.Array._import_from_c_capsule(type_capsule, array_capsule))
        # The scores the scan returns without being named (`_distance`, `_score`), after the named ones,
        # as pylance does; a row id is returned only when named (or asked for by flag), not for being read.
        for name in batch.schema.names:
            if name not in columns and name not in read_only and (
                    name in _SCORE_COLUMNS or (name in _SYSTEM_COLUMNS and name not in plain_sources)):
                fields.append(batch.schema.field(name))
                arrays.append(batch.column(name))
        out.append(pa.RecordBatch.from_arrays(arrays, schema=pa.schema(fields)))
    return pa.Table.from_batches(out, schema=out[0].schema)


def _normalize_columns(columns) -> Optional[List[str]]:
    if columns is None:
        return None
    if isinstance(columns, dict):
        if any(not isinstance(expr, str) for expr in columns.values()):
            raise TypeError("the columns of a projection are column names or SQL expressions")
        if _has_expressions(columns):
            return _expression_inputs(columns)
        # {"alias": "column"}: a rename of whole columns.
        return list(columns.values())
    if isinstance(columns, str):
        raise TypeError("columns must be a list of column names")
    return [str(c) for c in columns]


def _path_parts(text: str) -> List[str]:
    """A field path's segments: `a.b`, with back-quoted segments for names with other characters
    (`` `meta-data`.`user-id` ``)."""
    parts, current, quoted, i = [], "", False, 0
    while i < len(text):
        c = text[i]
        if c == "`":
            if quoted and i + 1 < len(text) and text[i + 1] == "`":
                current += "`"  # a doubled backtick inside a quoted name
                i += 2
                continue
            quoted = not quoted
        elif c == "." and not quoted:
            parts.append(current)
            current = ""
        else:
            current += c
        i += 1
    parts.append(current)
    return parts


def _resolve_path(schema: pa.Schema, text: str) -> Optional[List[str]]:
    """The fields a column path names, as Lance resolves it: a top-level name as written first, then
    each segment by its exact name, else by its only case-insensitive match. None: no such field."""
    if text in schema.names:
        return [text]
    fields = list(schema)
    out = []
    for i, part in enumerate(_path_parts(text)):
        if i > 0:
            if not pa.types.is_struct(node.type):
                return None
            fields = [node.type.field(k) for k in range(node.type.num_fields)]
        exact = [f for f in fields if f.name == part]
        loose = [f for f in fields if f.name.lower() == part.lower()]
        node = exact[0] if exact else (loose[0] if len(loose) == 1 else None)
        if node is None:
            return None
        out.append(node.name)
    return out


def _rename(table: pa.Table, columns) -> pa.Table:
    if _has_expressions(columns):
        return _evaluate_projection(table, columns)
    if isinstance(columns, dict):
        names = list(columns.keys()) + [n for n in table.column_names if n in ("_rowid", "_rowaddr")]
        return table.rename_columns(names)
    return table


class IOStats:
    """File I/O of a dataset since its last io_stats_incremental() call (pylance's attribute names):
    read and write operations (one ranged read or one written file's bytes each) and the bytes moved."""

    __slots__ = ("read_iops", "read_bytes", "write_iops", "written_bytes")

    def __init__(self, read_iops: int = 0, read_bytes: int = 0, write_iops: int = 0, written_bytes: int = 0):
        self.read_iops = read_iops
        self.read_bytes = read_bytes
        self.write_iops = write_iops
        self.written_bytes = written_bytes

    def __repr__(self) -> str:
        return (f"IOStats(read_iops={self.read_iops}, read_bytes={self.read_bytes}, "
                f"write_iops={self.write_iops}, written_bytes={self.written_bytes})")


class ScanStatistics:
    """What one scan did, passed to ``scan_stats_callback`` once per scan (pylance's attribute names).

    ``index_cache_hits`` / ``index_cache_misses`` count the index lookups the scan made that the index cache
    answered / that had to load the index from its files (see nanolance/work_stats.hpp). ``parts_loaded``
    is the number of those misses. ``iops``, ``requests`` and ``bytes_read`` are the process-wide file reads
    made while the scan ran, so they include reads by other threads. ``indices_loaded`` and
    ``index_comparisons`` are not measured and stay 0."""

    __slots__ = ("all_counts", "bytes_read", "index_cache_hits", "index_cache_misses", "index_comparisons",
                 "indices_loaded", "iops", "parts_loaded", "requests")

    def __init__(self, all_counts=None, bytes_read: int = 0, index_cache_hits: int = 0,
                 index_cache_misses: int = 0, index_comparisons: int = 0, indices_loaded: int = 0,
                 iops: int = 0, parts_loaded: int = 0, requests: int = 0):
        self.all_counts = dict(all_counts or {})
        self.bytes_read = bytes_read
        self.index_cache_hits = index_cache_hits
        self.index_cache_misses = index_cache_misses
        self.index_comparisons = index_comparisons
        self.indices_loaded = indices_loaded
        self.iops = iops
        self.parts_loaded = parts_loaded
        self.requests = requests

    def __repr__(self) -> str:
        return ("ScanStatistics(" + ", ".join(f"{name}={getattr(self, name)!r}" for name in self.__slots__) + ")")


def _scan_counters() -> tuple:
    with native():
        hits, misses = _nanolance._index_cache_counters()
        reads, read_bytes, _, _ = _nanolance._io_counters()
    return hits, misses, reads, read_bytes


def _scan_statistics(before: tuple, after: tuple) -> ScanStatistics:
    hits, misses, reads, read_bytes = (now - was for now, was in zip(after, before))
    return ScanStatistics(all_counts={"index_cache_hits": hits, "index_cache_misses": misses},
                          bytes_read=read_bytes, index_cache_hits=hits, index_cache_misses=misses,
                          iops=reads, parts_loaded=misses, requests=reads)


def _is_vector_column(storage) -> bool:
    """A vector column: a fixed-size list, or a multivector column (a list of fixed-size lists)."""
    return pa.types.is_fixed_size_list(storage) or (
        pa.types.is_list(storage) and pa.types.is_fixed_size_list(storage.value_type))


def _rq_signs(model, dim: int, num_bits: int) -> bytes:
    """The fast rotation's sign bytes of a build_rq_model (JSON text, bytes or a dict), checked against the
    column's dimension and num_bits. A dense rotation is refused."""
    import json

    if isinstance(model, dict):
        spec = model
    else:
        spec = json.loads(model.decode() if isinstance(model, (bytes, bytearray)) else str(model))
    if spec.get("rotation_type") != "fast" or spec.get("rotate_mat_position") is not None:
        raise unsupported("rabitq_model with a dense rotation")
    if int(spec.get("code_dim", -1)) != dim:
        raise ValueError(f"rabitq_model is for dimension {spec.get('code_dim')}, not {dim}")
    if int(spec.get("num_bits", -1)) != int(num_bits):
        raise ValueError(f"rabitq_model is for num_bits {spec.get('num_bits')}, not {num_bits}")
    return bytes(int(b) for b in spec["fast_rotation_signs"])


class LanceDataset(pa.dataset.Dataset):
    """A Lance dataset at a version. Mirrors ``lance.LanceDataset``."""

    def __init__(
        self,
        uri: Union[str, Path],
        version: Optional[Union[int, str]] = None,
        block_size: Optional[int] = None,
        index_cache_size: Optional[int] = None,
        metadata_cache_size: Optional[int] = None,
        commit_lock=None,
        storage_options: Optional[Dict[str, str]] = None,
        serialized_manifest: Optional[bytes] = None,
        default_scan_options: Optional[Dict[str, Any]] = None,
        metadata_cache_size_bytes: Optional[int] = None,
        index_cache_size_bytes: Optional[int] = None,
        read_params: Optional[Dict[str, Any]] = None,
        session=None,
        **kwargs,
    ):
        self._uri = _path_of(uri)
        self._log_uri = _display_uri(uri, self._uri)
        if index_cache_size is not None:
            warnings.warn("index_cache_size is deprecated; use index_cache_size_bytes instead",
                          DeprecationWarning, stacklevel=2)
        self._session = session if session is not None else Session(
            index_cache_size_bytes=index_cache_size_bytes, metadata_cache_size_bytes=metadata_cache_size_bytes)
        self._index_cache_hits = 0
        self._index_cache_misses = 0
        if isinstance(version, str):
            # A tag's branch is read from the dataset's root (tags are kept there), so the root comes first.
            with native():
                probe = _nanolance._ds_info(self._uri, None)
            root = _root_of(self._uri, probe["branch"])
            branch, version = _tag_target(root, version, ValueError)
            self._uri = _branch_uri(root, branch) if branch is not None else root
        self._storage_options = storage_options
        self._default_scan_options = dict(default_scan_options or {})
        try:
            with native():
                if self._uri.startswith("s3://") and storage_options is not None:
                    # The bucket's options (pylance's storage_options keys) apply to the reads of this open;
                    # an open without them keeps the bucket's current ones (a write in progress, an earlier open).
                    options = {str(k): str(v) for k, v in storage_options.items()}
                    _nanolance._set_storage_options(self._uri, options)
                info = _nanolance._ds_info(self._uri, version)
        except Exception:
            _native_log.loading(self._log_uri, status="error")
            raise
        self._root = _root_of(self._uri, info["branch"])
        _native_log.loading(self._log_uri, status="success", version=int(info["version"]))
        _native_log.debug("nanolance::dataset", f"opened {self._log_uri} at version {int(info['version'])}")
        self._pinned = version is not None
        self._set_info(info)

    def _set_info(self, info: dict) -> None:
        self._info = info
        self._version = int(info["version"])
        self._schema_cache = None
        self._fragment_message_cache = None
        if getattr(self, "_session", None) is not None:
            note_manifest(self)
        if getattr(self, "_io_mark", None) is None:  # io_stats_incremental() counts from the open
            self._io_mark = _nanolance._io_counters()

    def session(self) -> Session:
        """This dataset's session: the caches and budgets its reads are accounted to."""
        return self._session

    def _fragment_messages(self) -> Dict[int, bytes]:
        """This version's fragments as the manifest encodes them (lance.table.DataFragment), by id."""
        if self._fragment_message_cache is None:
            from nanolance.lance._transactions import _fragment_id

            with native():
                messages = _nanolance._ds_fragment_messages(self._uri, self._version)
            self._fragment_message_cache = {_fragment_id(m): bytes(m) for m in messages}
        return self._fragment_message_cache

    def _refresh_latest(self, operation: str) -> None:
        """Move to the latest version after a commit of this object's (reported to a namespace that
        manages the table's versions). ``operation`` names the commit's transaction, as Lance logs it."""
        before = self._version
        with native():
            self._set_info(_nanolance._ds_info(self._uri, None))
        _native_log.new_versions(getattr(self, "_log_uri", self._uri), self._uri, before, self._version,
                                 operation)
        if getattr(self, "_ns_managed", False) and self._version > before:
            _report_versions(self, before)

    def _attach_namespace(self, namespace_client, table_id, managed: bool) -> None:
        self._namespace_client = namespace_client
        self._table_id = list(table_id) if table_id is not None else None
        self._ns_managed = bool(managed)

    @classmethod
    def from_pydantic_model(cls, model, data, uri, **kwargs) -> "LanceDataset":
        """Write a list of pydantic ``model`` instances as a new dataset at ``uri``."""
        try:
            from pydantic import BaseModel
        except ImportError as exc:  # pragma: no cover
            raise ImportError("from_pydantic_model needs pydantic") from exc
        if not (isinstance(model, type) and issubclass(model, BaseModel)):
            raise TypeError(f"model must be a pydantic BaseModel subclass, got {model!r}")
        if not isinstance(data, list):
            raise TypeError("data must be provided as a list of model instances")
        from nanolance.lance.pydantic import _pydantic_reader

        return write_dataset(_pydantic_reader(data, None, model), uri, **kwargs)

    # ── identity ──────────────────────────────────────────────────────────────────────────────────

    @property
    def uri(self) -> str:
        return self._uri

    @property
    def version(self) -> int:
        return self._version

    def _index_cache_enabled(self) -> bool:
        # index_cache_size_bytes=0: no index cache for this handle; each search loads its indices afresh.
        return self._session._index_budget() != 0

    def _count_index_cache(self, hits: int, misses: int) -> None:
        self._index_cache_hits = getattr(self, "_index_cache_hits", 0) + hits
        self._index_cache_misses = getattr(self, "_index_cache_misses", 0) + misses

    @property
    def _ds(self) -> "_DatasetBases":
        """pylance's inner dataset handle, as far as nanolance has one: ``base_paths()``."""
        return _DatasetBases(self)

    def add_bases(self, new_bases, transaction_properties: Optional[Dict[str, str]] = None) -> "LanceDataset":
        """Register ``new_bases`` (DatasetBasePath objects) in a new version, as pylance's add_bases does.
        Returns this dataset, moved to that version."""
        from nanolance.lance._transactions import LanceOperation

        operation = LanceOperation.UpdateBases([base for base in new_bases])
        properties = {str(k): str(v) for k, v in (transaction_properties or {}).items()}
        try:
            _commit_hand_built(self._uri, operation, self._version, properties, 20)
        except OSError as exc:
            if "Invalid user input" in str(exc):
                raise ValueError(str(exc)) from None  # pylance's add_bases raises its checks as ValueError
            raise
        self._refresh_latest("UpdateBases")
        return self

    @property
    def latest_version(self) -> int:
        with native():
            return int(_nanolance._ds_latest_version(self._uri))

    @property
    def data_storage_version(self) -> str:
        return self._info["data_storage_version"]

    @property
    def has_stable_row_ids(self) -> bool:
        return bool(self._info["reader_feature_flags"] & 2)

    @property
    def schema(self) -> pa.Schema:
        """The dataset's schema, with the row id columns its default scan options add (as Lance's)."""
        schema = _json_out_schema(self._data_schema)
        for option, name in (("with_row_id", "_rowid"), ("with_row_address", "_rowaddr")):
            if self._default_scan_options.get(option):
                schema = schema.append(pa.field(name, pa.uint64()))
        return schema

    @property
    def _data_schema(self) -> pa.Schema:
        """The schema of the data alone."""
        if self._schema_cache is None:
            with native():
                schema = pa.schema(_nanolance._ds_schema(self._uri, self._version))
            meta = self._info["schema_metadata"]
            if meta:
                schema = schema.with_metadata(meta)
            self._schema_cache = schema
        return self._schema_cache

    @property
    def max_field_id(self) -> int:
        """The highest field id the dataset has used: its schema's, and its data files' (a dropped
        column's id stays taken)."""
        with native():
            ids = [f["id"] for f in _nanolance._ds_fields(self._uri, self._version)]
        for fragment in self._info["fragments"]:
            for f in fragment["files"]:
                ids.extend(int(i) for i in f["fields"])
        return max(ids, default=-1)

    @property
    def partition_expression(self):
        return None

    def __len__(self) -> int:
        return self.count_rows()

    def __repr__(self) -> str:
        return f"LanceDataset(uri={self._uri!r}, version={self._version})"

    def __getstate__(self):
        return {"uri": self._uri, "version": self._version, "pinned": self._pinned}  # no credentials pickled

    def __reduce__(self):  # over pyarrow.dataset.Dataset's, which would pickle a native dataset
        return (_restore_dataset, (self.__getstate__(),))

    def __setstate__(self, state):
        self.__init__(state["uri"], version=state["version"])
        self._pinned = state.get("pinned", True)

    def __copy__(self):
        return LanceDataset(self._uri, version=self._version, storage_options=self._storage_options)

    # ── versions ──────────────────────────────────────────────────────────────────────────────────

    def tracked_files(self, progress=None) -> pa.RecordBatchReader:
        """Every file the dataset's versions reference: each version's manifest, transaction, data and
        deletion files. Schema: version (int64), base_uri, path (relative to base_uri), type. The order
        is not defined."""
        manifest_name = lambda version: f"_versions/{2**64 - 1 - version}.manifest"  # Lance's v2 names
        txn_dir = os.path.join(self._uri, "_transactions")
        txns = {}  # the version a transaction file commits: its read version + 1
        for name in (os.listdir(txn_dir) if os.path.isdir(txn_dir) else []):
            head = name.split("-", 1)[0]
            if head.isdigit():
                txns.setdefault(int(head) + 1, []).append(name)
        rows = []  # (version, path, type)
        for entry in self._versions_raw():
            version = int(entry["version"])
            with native():
                info = _nanolance._ds_info(self._uri, version)
            rows.append((version, manifest_name(version), "manifest"))
            rows += [(version, f"_transactions/{name}", "transaction file") for name in txns.get(version, [])]
            for fragment in info["fragments"]:
                rows += [(version, f"data/{fi['path']}", "data file") for fi in fragment["files"]]
                if fragment["deletion_file"]:
                    rows.append((version, fragment["deletion_file"], "deletion file"))
        schema = pa.schema([pa.field("version", pa.int64()), pa.field("base_uri", _DICT_I32),
                            pa.field("path", pa.utf8()), pa.field("type", _DICT_I8)])
        batch = pa.RecordBatch.from_arrays(
            [pa.array([r[0] for r in rows], pa.int64()), _dictionary([self._uri] * len(rows), pa.int32()),
             pa.array([r[1] for r in rows], pa.utf8()), _dictionary([r[2] for r in rows], pa.int8())],
            schema=schema)
        return pa.RecordBatchReader.from_batches(schema, [batch])

    def all_files(self) -> pa.RecordBatchReader:
        """Every file physically present under the dataset's root (the primary store only). Schema:
        base_uri, path (relative to base_uri), size_bytes, last_modified (UTC)."""
        rows = []
        for dirpath, _, names in os.walk(self._uri):
            for name in names:
                full = os.path.join(dirpath, name)
                stat = os.stat(full)
                rows.append((os.path.relpath(full, self._uri).replace(os.sep, "/"), stat.st_size,
                             datetime.fromtimestamp(stat.st_mtime, tz=timezone.utc)))
        schema = pa.schema([pa.field("base_uri", _DICT_I32), pa.field("path", pa.utf8()),
                            pa.field("size_bytes", pa.int64()),
                            pa.field("last_modified", pa.timestamp("us", tz="UTC"))])
        batch = pa.RecordBatch.from_arrays(
            [_dictionary([self._uri] * len(rows), pa.int32()), pa.array([r[0] for r in rows], pa.utf8()),
             pa.array([r[1] for r in rows], pa.int64()),
             pa.array([r[2] for r in rows], pa.timestamp("us", tz="UTC"))], schema=schema)
        return pa.RecordBatchReader.from_batches(schema, [batch])

    def _versions_raw(self) -> List[dict]:
        with native():
            return _nanolance._ds_versions(self._uri)

    def versions(self) -> List[Version]:
        with native():
            raw = _nanolance._ds_versions(self._uri)
        out = []
        for v in raw:
            with native():
                info = _nanolance._ds_info(self._uri, int(v["version"]))
            out.append(
                {
                    "version": int(v["version"]),
                    "timestamp": datetime.fromtimestamp(v["timestamp_ns"] / 1e9),
                    "metadata": _version_summary(info),
                }
            )
        return out

    def version_refs(self) -> List[Dict[str, int]]:
        """Every version, oldest first, as ``{"version": n}`` (main branch only)."""
        with native():
            return [{"version": int(v["version"])} for v in _nanolance._ds_versions(self._uri)]

    @property
    def tags(self) -> "Tags":
        return Tags(self)

    @property
    def branches(self) -> "Branches":
        return Branches(self)

    def cleanup_old_versions(self, older_than: Optional[timedelta] = None, retain_versions: Optional[int] = None, *,
                             delete_unverified: bool = False, error_if_tagged_old_versions: bool = True,
                             delete_rate_limit: Optional[int] = None,
                             versions: Optional[List[int]] = None) -> "CleanupStats":
        """Remove old versions and the files only they use, as Lance's cleanup removes them: the
        version this dataset is at, newer ones and tagged ones are kept; files no version references
        are removed only once 7 days old (unless ``delete_unverified``). ``older_than`` defaults to
        two weeks when nothing else selects versions."""
        _, stats, _, _ = self._cleanup(older_than, retain_versions, delete_unverified, error_if_tagged_old_versions,
                                       delete_rate_limit, versions, True, 0)
        return stats

    def explain_cleanup_old_versions(self, older_than: Optional[timedelta] = None,
                                     retain_versions: Optional[int] = None, *, delete_unverified: bool = False,
                                     error_if_tagged_old_versions: bool = True,
                                     delete_rate_limit: Optional[int] = None, versions: Optional[List[int]] = None,
                                     include_files: bool = False, max_files: int = 1000) -> "CleanupExplanation":
        """What ``cleanup_old_versions`` would remove, removing nothing."""
        if max_files <= 0:
            raise ValueError("max_files must be positive")
        read_version, stats, files, truncated = self._cleanup(
            older_than, retain_versions, delete_unverified, error_if_tagged_old_versions, delete_rate_limit,
            versions, False, int(max_files) if include_files else 0)
        return CleanupExplanation(read_version, stats, [CleanupCandidateFile(**f) for f in files], truncated,
                                  int(max_files) if include_files else 0)

    def _cleanup(self, older_than, retain_versions, delete_unverified, error_if_tagged, delete_rate_limit, versions,
                 execute, max_files):
        if older_than is None and retain_versions is None and versions is None:
            older_than = timedelta(days=14)
        older_than_ns = None
        if older_than is not None:
            older_than_ns = (older_than.days * 86400 + older_than.seconds) * 10**9 + older_than.microseconds * 1000
        if retain_versions is not None and int(retain_versions) <= 0:
            raise OSError(f"Invalid user input: retain_versions must be greater than 0, got {int(retain_versions)}")
        with _ref_errors():
            read_version, stats, files, truncated = _nanolance._ds_cleanup(
                self._uri, self._version, older_than_ns, None if retain_versions is None else int(retain_versions),
                bool(delete_unverified), bool(error_if_tagged),
                None if delete_rate_limit is None else int(delete_rate_limit),
                None if versions is None else [int(v) for v in versions], bool(execute), int(max_files))
        return int(read_version), CleanupStats(**stats), files, bool(truncated)

    @staticmethod
    def drop(base_uri, storage_options: Optional[Dict[str, str]] = None,
             ignore_not_found: Optional[bool] = None) -> None:
        """Delete the dataset and everything under ``base_uri``. Refused (ValueError) unless the path
        holds a manifest that reads, as Lance refuses, so a parent directory given by mistake survives."""
        _register_storage(base_uri, storage_options)
        with _ref_errors():
            _nanolance._ds_drop(_path_of(base_uri), bool(ignore_not_found))

    @property
    def _branch(self) -> Optional[str]:
        """The branch this dataset's version is on (None: main)."""
        return self._info["branch"] or None

    def create_branch(self, name: str, reference=None) -> "LanceDataset":
        """Create branch ``name`` forked from ``reference``: this dataset's version on its branch (``None``), an
        int version of it, a tag, or ``(branch, version)`` (``"main"`` or None is main; a None version is that
        branch's latest). Returns the branch at its first version, opened at ``<root>/tree/<name>``."""
        branch, version = _reference(self, reference, (self._branch, self._version))
        if version == 0:
            version = _latest_of(self._root, branch)
        with _branch_errors():
            _nanolance._ds_create_branch(self._root, str(name), branch, int(version))
        return LanceDataset(_branch_uri(self._root, str(name)), storage_options=self._storage_options)

    def shallow_clone(self, target_path, reference, storage_options: Optional[Dict[str, str]] = None,
                      **kwargs) -> "LanceDataset":
        """Clone ``reference`` (an int version of this dataset's branch, a tag, or ``(branch, version)``) into a new
        dataset at ``target_path``. The clone's files stay in this dataset, reached through a base path; nothing
        is copied. Returns the clone, opened."""
        return self._clone(target_path, reference, False, storage_options, kwargs)

    def deep_clone(self, target_path, reference, storage_options: Optional[Dict[str, str]] = None,
                   **kwargs) -> "LanceDataset":
        """As ``shallow_clone``, but the data, deletion and index files the version names are copied into the
        clone, which reads on after this dataset is deleted."""
        return self._clone(target_path, reference, True, storage_options, kwargs)

    def _clone(self, target_path, reference, deep: bool, storage_options, kwargs) -> "LanceDataset":
        target = _path_of(target_path)
        _register_storage(target, storage_options)
        if isinstance(reference, str):
            branch, version = _tag_target(self._root, reference, OSError)
        else:
            branch, version = _reference(self, reference, (self._branch, self._version))
        if version == 0:
            version = _latest_of(self._root, branch)
        with _clone_errors():
            _nanolance._ds_clone(self._root, branch, int(version), target, bool(deep))
        if storage_options is None:
            storage_options = self._storage_options
        return LanceDataset(target, storage_options=storage_options, **kwargs)

    def checkout_version(self, version) -> "LanceDataset":
        if isinstance(version, str):
            version = _tag_target(self._root, version, OSError)
        if isinstance(version, tuple):
            branch, number = version
            if branch in (None, "main"):
                return LanceDataset(self._root, version=number, storage_options=self._storage_options)
            uri = _existing_branch_uri(self._root, branch)
            return LanceDataset(uri, version=number, storage_options=self._storage_options)
        if version is None:
            return LanceDataset(self._uri, storage_options=self._storage_options)
        return LanceDataset(self._uri, version=version, storage_options=self._storage_options)

    def checkout_latest(self) -> "LanceDataset":
        with native():
            self._set_info(_nanolance._ds_info(self._uri, None))
        self._pinned = False
        return self

    def restore(self) -> None:
        with native():
            _nanolance._ds_restore(self._uri, self._version, self._version)
        self._refresh_latest("Restore")

    # ── config and metadata ───────────────────────────────────────────────────────────────────────

    def config(self) -> Dict[str, str]:
        return dict(self._info["config"])

    def update_config(self, values: Dict[str, Optional[str]], *, replace: bool = False) -> Dict[str, str]:
        current = self.config()
        remove = [k for k, v in values.items() if v is None]
        if replace:
            remove = sorted(set(remove) | (set(current) - set(values)))
        upsert = {k: str(v) for k, v in values.items() if v is not None}
        with native():
            _nanolance._ds_update_config(self._uri, upsert, remove, self._version)
        self._refresh_latest("UpdateConfig")
        return self.config()

    def delete_config_keys(self, keys: List[str]) -> None:
        with native():
            _nanolance._ds_update_config(self._uri, {}, list(keys), self._version)
        self._refresh_latest("UpdateConfig")

    @property
    def metadata(self) -> Dict[str, str]:
        return dict(self._info["table_metadata"])

    def update_metadata(self, values: Dict[str, Optional[str]], *, replace: bool = False) -> Dict[str, str]:
        merged = {} if replace else self.metadata
        for k, v in values.items():
            if v is None:
                merged.pop(k, None)
            else:
                merged[k] = str(v)
        with native():
            _nanolance._ds_update_table_metadata(self._uri, merged, True, self._version)
        self._refresh_latest("UpdateConfig")
        return self.metadata

    @property
    def schema_metadata(self) -> Dict[str, str]:
        return {k.decode(): v.decode() for k, v in self._info["schema_metadata"].items()}

    def update_schema_metadata(self, values: Dict[str, Optional[str]], *, replace: bool = False) -> Dict[str, str]:
        merged = {} if replace else self.schema_metadata
        for k, v in values.items():
            if v is None:
                merged.pop(k, None)
            else:
                merged[k] = str(v)
        with native():
            _nanolance._ds_update_schema_metadata(self._uri, merged, True, self._version)
        self._refresh_latest("UpdateConfig")
        return self.schema_metadata

    def replace_schema_metadata(self, new_metadata: Dict[str, str]) -> None:
        self.update_schema_metadata(new_metadata, replace=True)

    # ── fragments ─────────────────────────────────────────────────────────────────────────────────

    def get_fragments(self, filter=None) -> List["LanceFragment"]:
        if filter is not None:
            raise unsupported("get_fragments(filter=...)")
        from nanolance.lance.fragment import LanceFragment

        return [LanceFragment(self, f["id"], _info=f) for f in self._info["fragments"]]

    def get_fragment(self, fragment_id: int) -> Optional["LanceFragment"]:
        from nanolance.lance.fragment import LanceFragment

        for f in self._info["fragments"]:
            if f["id"] == fragment_id:
                return LanceFragment(self, fragment_id, _info=f)
        return None

    # ── reads ─────────────────────────────────────────────────────────────────────────────────────

    def scanner(
        self,
        columns=None,
        filter=None,
        limit: Optional[int] = None,
        offset: Optional[int] = None,
        nearest: Optional[dict] = None,
        batch_size: Optional[int] = None,
        batch_size_bytes: Optional[int] = None,
        batch_readahead: Optional[int] = None,
        fragment_readahead: Optional[int] = None,
        scan_in_order: Optional[bool] = None,
        fragments=None,
        full_text_query=None,
        *,
        prefilter: Optional[bool] = None,
        with_row_id: Optional[bool] = None,
        with_row_address: Optional[bool] = None,
        use_stats: Optional[bool] = None,
        fast_search: Optional[bool] = None,
        io_buffer_size: Optional[int] = None,
        late_materialization=None,
        use_scalar_index: Optional[bool] = None,
        include_deleted_rows: Optional[bool] = None,
        scan_stats_callback=None,
        strict_batch_size: Optional[bool] = None,
        order_by=None,
        disable_scoring_autoprojection: Optional[bool] = None,
        substrait_filter=None,
        blob_handling=None,
        index_segments=None,
        row_addr_allowlist=None,
        row_addr_blocklist=None,
        **kwargs,
    ) -> "LanceScanner":
        if kwargs:
            # pylance's scanner() takes no other keywords: a misspelled option is an error, not a full scan.
            raise TypeError(f"scanner() got an unexpected keyword argument '{next(iter(kwargs))}'")
        options = dict(self._default_scan_options)
        given = dict(
            columns=columns, filter=filter, limit=limit, offset=offset, nearest=nearest, batch_size=batch_size,
            fragments=fragments, full_text_query=full_text_query, with_row_id=with_row_id,
            with_row_address=with_row_address, include_deleted_rows=include_deleted_rows, order_by=order_by,
            substrait_filter=substrait_filter, scan_stats_callback=scan_stats_callback, blob_handling=blob_handling,
            use_scalar_index=use_scalar_index, prefilter=prefilter, fast_search=fast_search,
            disable_scoring_autoprojection=disable_scoring_autoprojection, batch_size_bytes=batch_size_bytes,
            index_segments=index_segments, row_addr_allowlist=row_addr_allowlist,
            row_addr_blocklist=row_addr_blocklist, late_materialization=late_materialization,
        )
        options.update({k: v for k, v in given.items() if v is not None})
        return LanceScanner(self, **options)

    def sql(self, sql: str) -> SqlQueryBuilder:
        """A SELECT over this dataset, as pylance's ``LanceDataset.sql`` (see ``_sql``)."""
        return SqlQueryBuilder(self, sql)

    def to_table(self, columns=None, filter=None, limit=None, offset=None, nearest=None, batch_size=None,
                 batch_size_bytes=None, batch_readahead=None, fragment_readahead=None, scan_in_order=None,
                 *, prefilter=None, with_row_id=None, with_row_address=None, use_stats=None, fast_search=None,
                 full_text_query=None, io_buffer_size=None, late_materialization=None, use_scalar_index=None,
                 include_deleted_rows=None, order_by=None, **kwargs) -> pa.Table:
        return self.scanner(
            columns=columns, filter=filter, limit=limit, offset=offset, nearest=nearest, batch_size=batch_size,
            full_text_query=full_text_query, with_row_id=with_row_id, with_row_address=with_row_address,
            include_deleted_rows=include_deleted_rows, order_by=order_by, use_scalar_index=use_scalar_index,
            prefilter=prefilter, fast_search=fast_search, **kwargs,
        ).to_table()

    def to_batches(self, columns=None, filter=None, limit=None, offset=None, nearest=None, batch_size=None,
                   batch_size_bytes=None, batch_readahead=None, fragment_readahead=None, scan_in_order=None,
                   *, prefilter=None, with_row_id=None, with_row_address=None, use_stats=None, full_text_query=None,
                   io_buffer_size=None, late_materialization=None, use_scalar_index=None,
                   strict_batch_size=None, order_by=None, **kwargs) -> Iterator[pa.RecordBatch]:
        scanner = self.scanner(
            columns=columns, filter=filter, limit=limit, offset=offset, nearest=nearest, batch_size=batch_size,
            batch_size_bytes=batch_size_bytes,
            full_text_query=full_text_query, with_row_id=with_row_id, with_row_address=with_row_address,
            order_by=order_by, use_scalar_index=use_scalar_index, prefilter=prefilter, **kwargs,
        )
        if strict_batch_size and batch_size:  # every batch of the size asked, the last one shorter
            return scanner._rebatch(scanner.to_table(), strict=True)
        return scanner.to_batches()

    def to_pandas(self, columns=None, filter=None, limit=None, offset=None, nearest=None, batch_size=None,
                  batch_readahead=None, fragment_readahead=None, scan_in_order=None, *, prefilter=None,
                  with_row_id=None, with_row_address=None, use_stats=None, fast_search=None, full_text_query=None,
                  io_buffer_size=None, late_materialization=None, blob_mode: str = "lazy", use_scalar_index=None,
                  include_deleted_rows=None, order_by=None, disable_scoring_autoprojection=None, **kwargs):
        """The scan as a pandas DataFrame (see :meth:`LanceScanner.to_pandas`); ``kwargs`` go to
        ``pyarrow.Table.to_pandas``. Mirrors ``lance.LanceDataset.to_pandas``."""
        return self.scanner(
            columns=columns, filter=filter, limit=limit, offset=offset, nearest=nearest, batch_size=batch_size,
            prefilter=prefilter, with_row_id=bool(with_row_id), with_row_address=bool(with_row_address),
            fast_search=fast_search, full_text_query=full_text_query, use_scalar_index=use_scalar_index,
            include_deleted_rows=include_deleted_rows, order_by=order_by,
            disable_scoring_autoprojection=disable_scoring_autoprojection,
        ).to_pandas(blob_mode=blob_mode, **kwargs)

    def head(self, num_rows: int, **kwargs) -> pa.Table:
        return self.to_table(limit=num_rows, **kwargs)

    def slice(self, start: int, end: int, columns=None) -> pa.Table:
        if start < 0:
            raise ValueError(f"start must be non-negative, got {start}")
        if end < start:
            raise ValueError(f"end ({end}) must be >= start ({start})")
        n = self.count_rows()
        start, end, _ = slice(start, end).indices(n)
        return self.to_table(columns=columns, offset=start, limit=max(end - start, 0))

    def io_stats_incremental(self) -> IOStats:
        """The file I/O done since the last call on this object (zero for the first call), then reset.

        Counted by nanolance's process-wide I/O counters, so reads by other dataset objects in the same
        process between two calls are included too."""
        with native():
            current = _nanolance._io_counters()
        mark = self._io_mark
        self._io_mark = current
        return IOStats(*(now - before for now, before in zip(current, mark)))

    def count_rows(self, filter=None, **kwargs) -> int:
        if filter is not None or kwargs:
            return self.scanner(filter=filter, **kwargs).count_rows()
        return sum(int(f["physical_rows"]) - int(f["deleted_rows"]) for f in self._info["fragments"])

    def take(self, indices, columns=None) -> pa.Table:
        wanted = _index_list(indices)
        names = _normalize_columns(columns)
        n = self.count_rows()
        for i in wanted:
            if i < 0 or i >= n:
                raise IndexError(f"index {i} is out of bounds for a dataset of {n} rows")
        return _json_out(_rename(self._take(wanted, names, addresses=False), columns))

    def _take_rows(self, row_ids, columns=None, **kwargs) -> pa.Table:
        return _json_out(_rename(self._take(self._row_addresses(_index_list(row_ids)), _normalize_columns(columns),
                                            addresses=True), columns))

    def _row_addresses(self, row_ids: List[int]) -> List[int]:
        """The addresses of rows given by id: the ids themselves without stable row ids (an address of a
        deleted row is left out, as pylance does; one outside the dataset raises), else where the
        fragments' row id sequences put them (a row id that is gone raises)."""
        with native():
            if not self.has_stable_row_ids:
                return list(_nanolance._ds_resolve_row_ids(self._uri, self._version, row_ids,
                                                           skip_missing=False, skip_deleted=True))
            return list(_nanolance._ds_resolve_row_ids(self._uri, self._version, row_ids))

    def take_rows(self, row_ids, columns=None, **kwargs) -> pa.Table:
        return self._take_rows(row_ids, columns, **kwargs)

    def _take(self, wanted: List[int], names, addresses: bool, with_row_id=False, with_row_address=False,
              blob_handling=None):
        blob_handling = _nanolance.BLOB_DESCRIPTIONS if blob_handling is None else blob_handling
        order = None
        versions_by_address = False
        address_requested = False
        derived = []  # system columns computed here rather than read
        if names is not None and any(n in _SYSTEM_COLUMNS for n in names):
            order = list(names)
            with_row_id = with_row_id or "_rowid" in names
            with_row_address = with_row_address or "_rowaddr" in names
            derived = [n for n in names if n in ("_rowoffset",) + _VERSION_COLUMNS]
            if any(n in _VERSION_COLUMNS for n in derived) and self.has_stable_row_ids:
                versions_by_address = True
                address_requested = with_row_address
                with_row_address = True
            if "_rowoffset" in derived and addresses:
                raise unsupported("_rowoffset when taking rows by id or address")
            names = [n for n in names if n not in _SYSTEM_COLUMNS]
            if not names and not (with_row_id or with_row_address):
                names, with_row_address = [], True  # something to count the rows by
        distinct = sorted(set(wanted))
        note_data_files(self)
        with native():
            table = pa.table(_nanolance._ds_take(self._uri, self._version, distinct, names, with_row_id,
                                                 with_row_address, addresses, blob_handling))
        if wanted != distinct:
            position = {row: k for k, row in enumerate(distinct)}
            table = table.take(pa.array([position[i] for i in wanted], pa.int64()))
        for column in derived:
            if column == "_rowoffset":
                table = table.append_column(pa.field(column, pa.uint64(), nullable=False),
                                            pa.array(wanted, pa.uint64()))
            else:
                table = table.append_column(column, self._row_versions(table.num_rows, table, column))
        if versions_by_address and not address_requested and "_rowaddr" in table.column_names:
            table = table.drop_columns(["_rowaddr"])
        if order is not None:
            return table.select(order)
        if names is not None:
            table = table.select(names + [c for c in ("_rowid", "_rowaddr") if c in table.column_names])
        return table

    def _row_versions(self, rows: int, table: Optional[pa.Table] = None, column: str = "_row_created_at_version",
                      scan: bool = False) -> pa.Array:
        """`_row_created_at_version` / `_row_last_updated_at_version`: Lance keeps them per row only
        with stable row ids (from the fragments' version sequences, found by the rows' addresses in
        `table`); without, every row reads as version 1, as in Lance 12. Lance 15 refuses them without
        stable row ids (lance-table-runtime rowids.rs), a take with OSError and a scan with ArrowInvalid."""
        if not self.has_stable_row_ids and _nanolance.get_compat() == "lance15":
            message = (f"Invalid user input: row version tracking requires stable row ids, version "
                       f"{self._version} does not use them")
            raise pa.ArrowInvalid("External error: " + message) if scan else OSError(message)
        if self.has_stable_row_ids:
            with native():
                created, updated = _nanolance._ds_row_versions(self._uri, self._version,
                                                               table.column("_rowaddr").to_pylist())
            return pa.array(created if column == "_row_created_at_version" else updated, pa.uint64())
        return pa.array([1] * rows, pa.uint64())

    def to_polars(self, batch_size: Optional[int] = None):
        """The dataset as a Polars LazyFrame (as LanceDB's ``Table.to_polars``): a scan of this
        pyarrow dataset, with Polars' projections and filters pushed down into it."""
        import polars as pl

        return pl.scan_pyarrow_dataset(self, batch_size=batch_size)

    # ── pyarrow.dataset.Dataset ─────────────────────────────────────────────────────────────────
    # A pyarrow Dataset, as pylance's is, so DuckDB's replacement scans, Polars' scan_pyarrow_dataset
    # and pyarrow's own consumers take it (scanner / to_table / to_batches / count_rows / schema with
    # projection and pyarrow-expression filters pushed down). The base class's other methods would act
    # on a native pyarrow dataset there is none of: each is overridden.

    @property
    def partition_expression(self):
        raise NotImplementedError("partitioning not yet supported")

    def replace_schema(self, schema):
        raise NotImplementedError(
            "Cannot replace the schema of a dataset.  This method exists for backwards compatibility with "
            "pyarrow.  Use replace_schema_metadata or replace_field_metadata to change the metadata")

    def join(self, right_dataset, keys, right_keys=None, join_type="left outer", left_suffix=None,
             right_suffix=None, coalesce_keys=True, use_threads=True):
        raise NotImplementedError("Versioning not yet supported in Rust")

    def join_asof(self, *args, **kwargs):
        raise NotImplementedError("join_asof is not supported on a Lance dataset; use to_table() first")

    def sort_by(self, *args, **kwargs):
        raise NotImplementedError("sort_by is not supported on a Lance dataset; use to_table(order_by=...)")

    def filter(self, *args, **kwargs):
        raise NotImplementedError("filter is not supported on a Lance dataset; use scanner(filter=...)")

    # ── blobs ───────────────────────────────────────────────────────────────────────────────────────

    def _blob_rows(self, blob_column: str, ids=None, addresses=None, indices=None):
        """The Locations read of `blob_column` for the selected rows, in selection order."""
        given = [(k, v) for k, v in (("ids", ids), ("addresses", addresses), ("indices", indices)) if v is not None]
        if len(given) != 1:
            raise ValueError("Exactly one of ids, addresses, or indices must be specified")
        kind, values = given[0]
        wanted = _index_list(values)
        if kind == "indices":
            n = self.count_rows()
            for i in wanted:
                if i < 0 or i >= n:
                    raise IndexError(f"index {i} is out of bounds for a dataset of {n} rows")
        # A blob field inside structs is named by its path ("info.blob"): the top-level column is
        # read, and the path walked down to it, a parent's nulls carried to the child.
        parts = [blob_column] if blob_column in self._data_schema.names else _path_parts(blob_column)
        if parts[0] not in self._data_schema.names:
            raise ValueError(f"column {blob_column!r} does not exist")
        table = self._take(wanted, [parts[0]], addresses=kind != "indices",
                           with_row_address=True, blob_handling=_nanolance.BLOB_LOCATIONS)
        column = table.column(parts[0]).combine_chunks()
        for part in parts[1:]:
            if not pa.types.is_struct(column.type) or column.type.get_field_index(part) < 0:
                raise ValueError(f"column {blob_column!r} does not exist")
            column = column.flatten()[column.type.get_field_index(part)]
        if not pa.types.is_struct(column.type) or column.type.get_field_index("file") < 0:
            raise ValueError(f"column {blob_column!r} is not a blob column")
        return table.column("_rowaddr").to_pylist(), column.to_pylist()

    def take_blobs(self, blob_column: str, ids=None, addresses=None, indices=None) -> List[Optional["BlobFile"]]:
        """One file-like :class:`lance.BlobFile` per selected row (``None`` for a null value)."""
        from .blob import BlobFile

        _, rows = self._blob_rows(blob_column, ids, addresses, indices)
        return [None if r is None else
                BlobFile(r["file"], r["kind"] == 3, 0 if r["kind"] == 2 else r["position"], r["size"])
                for r in rows]

    def read_blobs(self, blob_column: str, ids=None, addresses=None, indices=None, *, io_buffer_size=None,
                   preserve_order=None) -> List[Tuple[int, Optional[bytes]]]:
        """``(row_address, bytes)`` per selected row (``None`` for a null value), in selection order."""
        addrs, _ = self._blob_rows(blob_column, ids, addresses, indices)
        files = self.take_blobs(blob_column, ids=ids, addresses=addresses, indices=indices)
        return [(a, None if f is None else f.readall()) for a, f in zip(addrs, files)]

    def read_blob_ranges(self, blob_column: str, requests, *, selector: str, io_buffer_size=None,
                         preserve_order=None) -> List[Tuple[int, int, Optional[bytes]]]:
        """One ``(request_index, row_address, bytes)`` per ``(row, offset, length)`` request -- a
        blob-local byte range of the row ``selector`` names ("ids", "addresses" or "indices"); ``None``
        for a null blob. Results follow the request order. Mirrors ``lance.LanceDataset.read_blob_ranges``."""
        from .blob import BlobFile

        if selector not in ("ids", "addresses", "indices"):
            raise ValueError(f"selector must be one of 'ids', 'addresses', or 'indices', got \"{selector}\"")
        requests = [(int(row), int(offset), int(length)) for row, offset, length in requests]
        for i, (_, offset, length) in enumerate(requests):
            if offset + length >= 2**64:
                raise ValueError(f"Invalid user input: Blob range request {i} offset + length overflowed u64: "
                                 f"offset={offset}, length={length}")
        if not requests:
            return []
        addrs, rows = self._blob_rows(blob_column, **{selector: [row for row, _, _ in requests]})
        out = []
        for i, ((_, offset, length), addr, r) in enumerate(zip(requests, addrs, rows)):
            if r is None:
                out.append((i, addr, None))
                continue
            if offset + length > r["size"]:
                raise ValueError(f"Invalid user input: Blob range end {offset + length} exceeds blob size {r['size']}")
            blob = BlobFile(r["file"], r["kind"] == 3, 0 if r["kind"] == 2 else r["position"], r["size"])
            out.append((i, addr, blob.read_range(offset, length) if length else b""))
        return out

    def sample(self, num_rows: int, columns=None, randomize_order: bool = True, **kwargs) -> pa.Table:
        import random

        n = self.count_rows()
        rows = sorted(random.sample(range(n), min(num_rows, n)))
        if randomize_order:
            random.shuffle(rows)
        return self.take(rows, columns=columns)

    # ── writes ────────────────────────────────────────────────────────────────────────────────────

    def insert(self, data: ReaderLike, *, mode="append", **kwargs) -> None:
        new = write_dataset(data, self._uri, mode=mode, **kwargs)
        self._set_info(new._info)

    # ── changes ───────────────────────────────────────────────────────────────────────────────────

    def delete(self, predicate, *, conflict_retries: int = 10, retry_timeout=None) -> Dict[str, int]:
        """Delete the rows where `predicate` (SQL or a pyarrow expression) is true. One new version."""
        sql = _filter_sql(predicate)
        if sql is None:
            raise ValueError("delete needs a predicate")
        with native():
            deleted, _ = _nanolance._ds_delete(self._uri, sql, self._version)
        self._refresh_latest("Delete")
        return {"num_deleted_rows": int(deleted)}

    def update(self, updates: Dict[str, str], where: Optional[str] = None, conflict_retries: int = 10,
               retry_timeout=None) -> Dict[str, int]:
        """Set columns to SQL values on the rows `where` selects (every row when None)."""
        if not updates:
            raise ValueError("update needs at least one column to set")
        assignments = [(str(k), str(v)) for k, v in updates.items()]
        sql, allowlist = _filter_sql(where), None
        if _references_row_ids(sql):
            # `_rowid` / `_rowaddr` are read by the scan's Python filter, not the native update's: the rows
            # the predicate selects become a row-address allowlist for the native update. They are resolved on
            # the latest version, the one the update writes over (it is not retried on a conflict: addresses
            # name one version's rows).
            self.checkout_latest()
            addresses = self.to_table(columns=[], filter=sql, with_row_address=True).column("_rowaddr")
            allowlist, sql = serialize_row_addrs(addresses.to_pylist()), None
        _warn_mixed_format(self._info, self._uri)
        with native():
            updated, _ = _nanolance._ds_update(self._uri, sql, assignments, allowlist, self._version)
        self._refresh_latest("Update")
        return {"num_rows_updated": int(updated)}

    def merge_insert(self, on=None) -> "MergeInsertBuilder":
        return MergeInsertBuilder(self, on)

    def add_columns(self, transforms, read_columns=None, reader_schema=None, batch_size=None) -> None:
        """New columns: {name: SQL expression}, all-null fields (a pyarrow Field, list of Fields or
        Schema), or data (a table / reader with one row per row of the dataset)."""
        if isinstance(transforms, dict):
            columns = [(str(k), str(v)) for k, v in transforms.items()]
            self._check_new_columns([(name, None) for name, _ in columns])
            _warn_mixed_format(self._info, self._uri)
            with native():
                _nanolance._ds_add_columns_sql(self._uri, columns, self._version)
        elif isinstance(transforms, (pa.Field, pa.Schema)) or (
            isinstance(transforms, list) and transforms and all(isinstance(f, pa.Field) for f in transforms)
        ):
            fields = [transforms] if isinstance(transforms, pa.Field) else list(transforms)
            self._check_new_columns([(f.name, f.type) for f in fields])
            _warn_mixed_format(self._info, self._uri)
            with native():
                _nanolance._ds_add_columns_nulls(self._uri, pa.schema(fields), self._version)
        elif callable(transforms):
            _warn_mixed_format(self._info, self._uri)
            with _mixed_check_quiet():
                self._add_columns_udf(transforms, read_columns, batch_size)
            return
        else:
            reader = _coerce_reader(transforms, reader_schema)
            if _nanolance.get_compat() == "lance15":
                reader = _promote_legacy_blobs(reader)  # stored as Blob v2, as Lance 15 adds it
            self._check_new_columns([(f.name, f.type) for f in reader.schema])
            _warn_mixed_format(self._info, self._uri)
            with native():
                _nanolance._ds_add_columns_stream(self._uri, reader, self._version)
        self._refresh_latest("Merge")

    def _check_new_columns(self, columns) -> None:
        """Refuses new columns named as a column of the dataset, as pylance does: the same type is
        "already exists", another type a conflict. ``columns`` is (name, type), the type None for a SQL
        expression, whose type is not known yet."""
        existing = {f.name: f.type for f in self._data_schema}
        for name, new_type in columns:
            if name not in existing:
                continue
            if new_type is None or new_type == existing[name]:
                raise OSError(f"Invalid user input: Column {name} already exists in the dataset")
            raise OSError(f"Invalid user input: Type conflicts between {name}({_arrow_display(existing[name])}) "
                          f"and {name}({_arrow_display(new_type)})")

    def _add_columns_udf(self, transforms, read_columns, batch_size) -> None:
        """New columns computed by a function of each batch: a new data file per fragment, then one
        Merge commit -- what Lance does. A BatchUDF's checkpoint keeps the batches computed, so a run
        that fails resumes without computing them again; it is removed once the commit is made."""
        from nanolance.lance.udf import normalize_transform

        udf = normalize_transform(transforms, self, read_columns)
        fragments = []
        schema = None
        for fragment in self.get_fragments():
            table = fragment._new_columns(udf, read_columns, batch_size, cache=udf.cache)
            metadata, schema = fragment._write_columns(table, replace=False)
            fragments.append(metadata)
        if schema is None:  # no rows: the columns alone
            self.add_columns(list(udf.output_schema))
        else:
            LanceDataset.commit(self._uri, LanceOperation.Merge(fragments, schema), read_version=self._version)
        if udf.cache is not None:
            udf.cache.cleanup()
        self._refresh_latest("Merge")

    def truncate_table(self) -> None:
        """Delete every row, keeping the schema: a new version (Lance's delete("true"))."""
        self.delete("true")

    def merge(self, data_obj, left_on: str, right_on: Optional[str] = None, schema=None) -> None:
        """Add the columns of ``data_obj`` (a table, reader, dataset ...), matched to this dataset's
        rows on ``left_on`` = ``right_on`` (Lance's hash join: rows without a match get nulls; the
        right key column itself is not added)."""
        right_on = left_on if right_on is None else right_on
        if left_on not in self._data_schema.names and _resolve_path(self._data_schema, left_on) is None:
            raise OSError(f"Invalid user input: Column {left_on} does not exist in the left side dataset")
        if isinstance(data_obj, LanceDataset):
            right = data_obj.to_table()
        else:
            right = _coerce_reader(data_obj, schema).read_all()
        if right_on not in right.schema.names:
            raise OSError(f"Invalid user input: Column {right_on} does not exist in the right side dataset")
        for name in right.schema.names:
            if name != right_on and (name in self._data_schema.names):
                raise OSError(f"Invalid user input: Column {name} exists in both sides of the dataset")
        if right.num_rows == 0:
            raise OSError("Invalid user input: HashJoiner: No data")
        if any(f["deleted_rows"] for f in self._info["fragments"]):
            raise unsupported("merge into a dataset with deleted rows")
        if _nanolance.get_compat() == "lance15":
            _refuse_duplicate_join_keys(right, right_on)
        keys = self.to_table(columns=[left_on]).column(0)
        index: Dict[Any, int] = {}
        for row, key in enumerate(right.column(right_on).to_pylist()):
            if key is not None:
                index[key] = row  # a repeated key: its last row
        take = pa.array([index.get(k) for k in keys.to_pylist()], pa.int64())
        added = right.drop_columns([right_on]).take(take)
        fields = [f.with_nullable(True) if added.column(f.name).null_count else f for f in added.schema]
        added = pa.table(added.columns, schema=pa.schema(fields, metadata=added.schema.metadata))
        _warn_mixed_format(self._info, self._uri)
        with native():
            _nanolance._ds_add_columns_stream(self._uri, pa.RecordBatchReader.from_batches(
                added.schema, added.to_batches()), self._version)
        self._refresh_latest("Merge")

    def drop_columns(self, columns: List[str]) -> None:
        if isinstance(columns, str):
            columns = [columns]
        with native():
            _nanolance._ds_drop_columns(self._uri, [str(c) for c in columns], self._version)
        self._refresh_latest("Project")

    def alter_columns(self, *alterations) -> None:
        items = []
        for a in alterations:
            if not isinstance(a, dict) or "path" not in a:
                raise ValueError("each alteration must be a dict with a 'path'")
            unknown = [k for k in a if k not in ("path", "name", "nullable", "data_type")]
            if unknown:
                raise ValueError(f"Unknown key: {unknown[0]}")
            if not ({"name", "nullable", "data_type"} & set(a)):
                raise ValueError("At least one of name, nullable, or data_type must be specified")
            item = dict(a)
            if _resolve_path(self._data_schema, a["path"]) is None:
                raise OSError(f'Invalid user input: Column "{a["path"]}" does not exist in the dataset')
            if item.get("data_type") is not None:
                # pylance casts a column only within its family: integers, floats, or strings.
                old = {f.name: f.type for f in self._data_schema}.get(a["path"])
                if old is not None and _cast_family(old) != _cast_family(item["data_type"]):
                    raise OSError(f'Invalid user input: Cannot cast column "{a["path"]}" from {_arrow_display(old)} '
                                  f'to {_arrow_display(item["data_type"])}')
                item["data_type"] = pa.field("x", item["data_type"])
            items.append(item)
        with native():
            _nanolance._ds_alter_columns(self._uri, items, self._version)
        self._refresh_latest("Project")

    # ── indices ───────────────────────────────────────────────────────────────────────────────────

    @index_build
    def create_scalar_index(self, column: str, index_type: str, name: Optional[str] = None, *,
                            replace: bool = True, train: bool = True, fragment_ids: Optional[List[int]] = None,
                            index_uuid: Optional[str] = None, **kwargs) -> "LanceDataset":
        """Build a BTREE, BITMAP, LABEL_LIST, ZONEMAP, BLOOMFILTER or INVERTED (full-text) index on `column`, in Lance's
        own format: pylance and LanceDB use it as one they built. Commits a new version. ZONEMAP takes
        `rows_per_zone` (nanolance; pylance 12 has no argument for it).

        With `fragment_ids`, an INVERTED index is staged for those fragments under `index_uuid` and
        not committed (Lance's legacy distributed build): ``merge_index_metadata`` builds it once every
        part is staged. Other types build their segments with ``create_index_uncommitted``."""
        if isinstance(column, str):
            path = _resolve_path(self._data_schema, column)
            if path is not None:
                column = ".".join(path)  # the schema's own names, as Lance stores them
        config: Dict[str, Any] = {}
        is_config = hasattr(index_type, "index_type")
        if is_config:  # an IndexConfig: its type, and its parameters
            config = {str(k).lower(): v for k, v in dict(index_type.parameters or {}).items()}
            index_type = index_type.index_type
        kind = str(index_type).upper()
        if kind == "FTS":
            kind = "INVERTED"
        if kind == "JSON":  # only as an IndexConfig, as pylance takes it
            if not is_config:
                raise NotImplementedError('Only "BTREE", "BITMAP", "NGRAM", "ZONEMAP", "LABEL_LIST", "INVERTED", '
                                          '"BLOOMFILTER" or "RTREE" are supported for scalar columns.  Received JSON')
            return self._create_json_index(column, name, replace, config, fragment_ids)
        if fragment_ids is not None and kind in ("BTREE", "BITMAP", "LABEL_LIST", "ZONEMAP", "BLOOMFILTER", "NGRAM"):
            raise ValueError(f"{kind} distributed indexing uses create_index_uncommitted(..., "
                             f'index_type="{kind}", fragment_ids=...)')
        uuid_bytes = _parse_index_uuid(index_uuid)
        if kind == "INVERTED":
            if is_config and kwargs.get("document_granularity") is not None and \
                    _granularity_name(kwargs["document_granularity"]) == "list_element":
                # A list-element index takes its IndexConfig's parameters (positions for phrases). Other
                # INVERTED builds keep ignoring them, as they always have.
                kwargs = {**config, **kwargs}
            if fragment_ids is not None:
                return self._stage_inverted_part(column, name, fragment_ids, uuid_bytes, kwargs)
            return self._create_inverted_index(column, name, replace, kwargs)
        kwargs.pop("progress_callback", None)
        rows_per_zone = int(kwargs.pop("rows_per_zone", 0) or config.pop("rows_per_zone", 0) or 0)  # ZONEMAP
        # BLOOMFILTER: Lance's BloomFilterIndexBuilderParams (its defaults when 0 / absent)
        number_of_items = int(kwargs.pop("number_of_items", 0) or config.pop("number_of_items", 0) or 0)
        probability = float(kwargs.pop("probability", 0.0) or config.pop("probability", 0.0) or 0.0)
        if kind != "BLOOMFILTER" and (number_of_items or probability):
            raise ValueError(f"number_of_items and probability are BLOOMFILTER options, not {kind}'s")
        if kwargs or config:
            raise unsupported(f"create_scalar_index options {sorted(kwargs) + sorted(config)}")
        with native():
            _nanolance._ds_create_scalar_index(self._uri, str(column), kind, name or "", bool(replace), rows_per_zone,
                                               number_of_items, probability, None, self._version)
        self._refresh_latest("CreateIndex")
        return self

    # A JSON index's target_index_type and path (pylance's json.rs takes them). The other target types are
    # not built yet; the names pylance knows as target types are refused by name, the rest are pylance's errors.
    _JSON_REFUSED_TARGETS = ("bitmap", "zonemap", "bloomfilter", "ngram", "inverted", "rtree")
    _JSON_PATH = re.compile(r"\$(?:\.[A-Za-z0-9_]+)*|[A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)*|")

    def _create_json_index(self, column, name, replace, config, fragment_ids) -> "LanceDataset":
        """A JSON index: a BTREE over the values at `path` of a JSON column, as Lance's JsonIndexDetails."""
        if fragment_ids is not None:
            raise unsupported("distributed JSON indexes")
        for key in ("target_index_type", "path"):
            if key not in config:
                raise ValueError(f"a JSON index needs the parameter {key}")
        target = str(config["target_index_type"])
        if target.lower() == "json":
            fields = "JSON, Binary or LargeBinary" if _nanolance.get_compat() == "lance15" else "Binary or LargeBinary"
            raise ValueError(f"Invalid user input: A JSON index can only be created on a {fields} field.")
        if target.lower() in self._JSON_REFUSED_TARGETS:
            raise NotSupportedError(f"target_index_type '{target}' is not supported yet (supported: btree)")
        if target.lower() != "btree":
            raise ValueError(f"Invalid user input: No scalar index plugin found for name '{target}'")
        path = config["path"]
        if not isinstance(path, str):
            raise ValueError("a JSON index path must be a string")
        if self._JSON_PATH.fullmatch(path) is None:
            raise NotSupportedError(f"JSON index path '{path}' is not supported yet "
                                    "(supported: an optional '$', then dot-separated names)")
        with native():
            _nanolance._ds_create_scalar_index(self._uri, str(column), "BTREE", name or "", bool(replace), 0, 0, 0.0,
                                               path, self._version)
        self._refresh_latest("CreateIndex")
        return self

    _INVERTED_OPTIONS = ("base_tokenizer", "language", "with_position", "max_token_length", "lower_case", "stem",
                         "remove_stop_words", "custom_stop_words", "ascii_folding", "min_ngram_length",
                         "max_ngram_length", "prefix_only", "format_version", "block_size", "analyzer",
                         "split_identifiers", "split_on_numerics", "preserve_original", "index_operators",
                         # nanolance's own, for text in many scripts (fts_tokenizer.hpp, AnalyzerParams)
                         "unicode_normalize", "remove_marks", "arabic_normalize", "ascii_folding_keep_original")
    _CODE_FLAGS = ("split_identifiers", "split_on_numerics", "preserve_original", "index_operators")
    # The languages Lance's tokenizer knows (case-sensitive). pylance rejects any other name, whatever the
    # stemming and stop-word settings are.
    _INVERTED_LANGUAGES = ("Arabic", "Danish", "Dutch", "English", "Finnish", "French", "German", "Greek",
                           "Hungarian", "Italian", "Norwegian", "Portuguese", "Romanian", "Russian", "Spanish",
                           "Swedish", "Tamil", "Turkish")

    @classmethod
    def _inverted_analyzer(cls, params: dict) -> None:
        """Resolve `analyzer` as Lance does (tokenizer.rs: resolve and validate). The analyzer is 'text' or
        'code' (code when only base_tokenizer='code' is given). The code analyzer's defaults are Lance's:
        stemming and stop words off, split_on_numerics and preserve_original on. Its flags go into the
        params JSON; the text analyzer's do not (they are only ever false). base_tokenizer='ngram' (text
        analyzer) defaults stemming and stop words off, as Lance's apply_ngram_defaults does."""
        analyzer = params.pop("analyzer", None)
        base = params.get("base_tokenizer")
        if analyzer is None:
            analyzer = "code" if base == "code" else "text"
        elif analyzer not in ("text", "code"):
            raise ValueError(f"unknown analyzer '{analyzer}', expected 'text' or 'code'")
        if analyzer == "text" and base == "code":
            raise ValueError("base_tokenizer='code' requires analyzer='code'")
        if analyzer == "code" and base is not None and base != "code":
            raise ValueError(f"analyzer='code' requires base_tokenizer='code', got '{base}'")
        if analyzer == "text" and any(params.get(flag) for flag in cls._CODE_FLAGS):
            raise ValueError("code analyzer flags require analyzer='code'")
        language = params.get("language")
        if language is not None and language not in cls._INVERTED_LANGUAGES:
            raise ValueError(f"can't set tokenizer language to {language}: LanceError(Arrow): unknown variant "
                             f"`{language}`, expected one of " + ", ".join(f"`{n}`" for n in cls._INVERTED_LANGUAGES))
        if analyzer == "text" and base == "ngram":
            # apply_ngram_defaults: substrings stay searchable, so no stemming and no stop words by default.
            params.setdefault("stem", False)
            params.setdefault("remove_stop_words", False)
        if analyzer != "code":
            return
        params["base_tokenizer"] = "code"
        params.setdefault("stem", False)
        params.setdefault("remove_stop_words", False)
        params.setdefault("split_identifiers", False)
        params.setdefault("split_on_numerics", True)
        params.setdefault("preserve_original", True)
        params.setdefault("index_operators", False)

    @staticmethod
    def _inverted_format_and_block(params: dict) -> None:
        """Check `format_version` and `block_size` in `params` as Lance does (format.rs, tokenizer.rs,
        and the binding's conversions), and write the resolved format_version back into it."""
        import operator

        block = 128
        if params.get("block_size") is not None:
            block = operator.index(params["block_size"])
            if block < 0:
                raise OverflowError("can't convert negative int to unsigned")
            if block not in (128, 256):
                raise ValueError(f"FTS inverted index block_size must be one of 128 or 256, got {block}")
        code = params.get("base_tokenizer") == "code"
        version = params.get("format_version")
        if version is None:
            version = 3 if block == 256 or code else 2
        elif isinstance(version, str):
            text = version.strip()
            named = {"1": 1, "v1": 1, "V1": 1, "2": 2, "v2": 2, "V2": 2, "3": 3, "v3": 3, "V3": 3}
            if text not in named:
                raise ValueError(f"unsupported FTS format version {text}, expected 1, 2, or 3")
            version = named[text]
        elif isinstance(version, int) and 0 <= version <= 0xFFFFFFFF:
            version = int(version)  # a bool is an int here, as in the binding
            if version not in (1, 2, 3):
                raise ValueError(f"unsupported FTS format version {version}, expected 1, 2, or 3")
        else:
            raise ValueError("format_version must be 1, 2, 3, 'v1', 'v2', or 'v3'")
        if version < 3 and block == 256:
            raise ValueError(f"FTS format_version={version} is incompatible with block_size=256; use format_version=3")
        if version < 3 and code:
            raise ValueError(f"base_tokenizer='code' requires FTS format_version=3, got {version}")
        params["format_version"] = version
        params["block_size"] = block

    @staticmethod
    def _inverted_params(kwargs) -> str:
        """The analyzer settings among `kwargs` (taken out of it) as the native layer's JSON (also for tokenize)."""
        import json

        params = {}
        for key in list(kwargs):
            if key in LanceDataset._INVERTED_OPTIONS:
                value = kwargs.pop(key)
                if key == "language" and value is None:
                    # pylance's binding extracts the name as a str: None is a TypeError, not English.
                    raise TypeError("'None' is not an instance of 'str'")
                if value is not None or key in ("max_token_length", "custom_stop_words"):
                    params[key] = value
        for ignored in ("num_workers", "memory_limit", "progress", "train", "progress_callback"):
            kwargs.pop(ignored, None)
        if kwargs:
            raise unsupported(f"INVERTED index options {sorted(kwargs)}")
        LanceDataset._inverted_analyzer(params)
        LanceDataset._inverted_format_and_block(params)
        return json.dumps(params)

    @staticmethod
    def _document_granularity(kwargs) -> str:
        """The ``document_granularity`` argument (taken out of kwargs): "row" or "list_element"."""
        from nanolance.lance.query import DocumentGranularity

        value = kwargs.pop("document_granularity", None)
        if value is None:
            return DocumentGranularity.ROW.value
        try:
            return DocumentGranularity(value).value
        except ValueError:
            raise ValueError(f"unknown document granularity {value!r}") from None

    def _create_inverted_index(self, column, name, replace, kwargs) -> "LanceDataset":
        progress_callback = kwargs.pop("progress_callback", None)
        granularity = self._document_granularity(kwargs)
        params = self._inverted_params(kwargs)
        if isinstance(column, (list, tuple)):
            if len(column) != 1:
                raise unsupported("an index over more than one column")
            column = column[0]
        native_progress = None
        if progress_callback is not None:
            from nanolance.lance.progress import IndexProgress

            events = ("start", "progress", "complete")

            def native_progress(event, stage, total, unit, completed):
                # Every event carries its count: complete reports the stage's last one, as pylance's does.
                progress_callback(IndexProgress(events[event], stage, completed, total or None, unit))
        with _lance_errors():
            extra = () if native_progress is None else (native_progress,)  # the callback only when given
            _nanolance._ds_create_inverted_index(self._uri, str(column), name or "", bool(replace), params,
                                                 granularity, self._version, *extra)
        self._refresh_latest("CreateIndex")
        return self

    def _stage_inverted_part(self, column, name, fragment_ids, uuid_bytes, kwargs) -> "LanceDataset":
        """One part of a legacy distributed INVERTED build: what to index, under
        _indices/<index_uuid>/, for merge_index_metadata to build."""
        import json
        import uuid as uuid_module

        if self._document_granularity(kwargs) != "row":
            raise unsupported("a distributed INVERTED build over list elements")
        params = self._inverted_params(kwargs)
        fragments = sorted({int(f) for f in fragment_ids})
        known = {f["id"] for f in self._info["fragments"]}
        missing = [f for f in fragments if f not in known]
        if missing:
            raise ValueError(f"fragment_ids {missing} do not exist in dataset version {self._version}")
        if self._field(str(column)) is None:
            raise ValueError(f"column '{column}' does not exist")
        segment = str(uuid_module.UUID(bytes=uuid_bytes)) if uuid_bytes else str(uuid_module.uuid4())
        part = {"column": str(column), "name": name or "", "params": json.loads(params),
                "dataset_version": self._version, "fragment_ids": fragments}
        with _lance_errors():
            _nanolance._index_stage_write(self._uri, segment, f"part_{fragments[0]}_nanolance.json",
                                          json.dumps(part).encode())
        return self

    def merge_index_metadata(self, index_uuid: str, index_type: str, batch_readhead: Optional[int] = None,
                             progress_callback=None) -> None:
        """Build the INVERTED index staged in parts under `index_uuid` (create_scalar_index with
        fragment_ids), over the union of their fragments. Does not commit: commit it with
        ``LanceDataset.commit(uri, LanceOperation.CreateIndex([...], []), read_version)``."""
        import json

        from nanolance.lance.indices import SupportedDistributedIndices
        from nanolance.lance.progress import IndexProgress

        t = str(index_type).upper()
        valid = {member.name for member in SupportedDistributedIndices}
        if t not in valid:
            raise NotImplementedError(f"Only {', '.join(sorted(valid))} are supported, received {index_type}")
        uuid_bytes = _parse_index_uuid(index_uuid)
        if t == "BTREE":
            raise ValueError("Invalid user input: BTree distributed indexing no longer supports merge_index_metadata; "
                             "build segments, optionally merge groups with merge_existing_index_segments(...), "
                             "and commit with commit_existing_index_segments(...)")
        if t != "INVERTED":
            raise ValueError("Invalid user input: Vector distributed indexing no longer supports "
                             "merge_index_metadata; build segments, optionally merge groups with "
                             "merge_existing_index_segments(...), and commit with "
                             "commit_existing_index_segments(...)")

        def report(event, stage, completed=None, total=None, unit=""):
            if progress_callback is not None:
                progress_callback(IndexProgress(event, stage, completed, total, unit))

        directory = os.path.join(self._uri, "_indices", str(index_uuid))
        with _lance_errors():
            staged = _nanolance._index_stage_read(self._uri, str(index_uuid))
        if not staged:
            raise OSError(f"No partition metadata files found in index directory: {directory}")
        names = [name for name, _ in staged]
        report("start", "read_partition_metadata", 0, len(names), "partitions")
        parts = []
        for i, (_, text) in enumerate(staged):
            parts.append(json.loads(text))
            report("progress", "read_partition_metadata", i + 1, len(names), "partitions")
        report("complete", "read_partition_metadata", len(names), len(names), "partitions")
        fragments = sorted({f for p in parts for f in p["fragment_ids"]})
        first = parts[0]
        report("start", "remap_partition_files", 0, len(fragments), "fragments")
        with _lance_errors():
            _nanolance._index_build_segment(self._uri, first["column"], "INVERTED", first["name"],
                                            min(p["dataset_version"] for p in parts), fragments, uuid_bytes,
                                            json.dumps(first["params"]), {}, None, None)
        with _lance_errors():  # built: the staged parts are done with (kept if the build failed)
            _nanolance._index_stage_remove(self._uri, str(index_uuid), names)
        report("progress", "remap_partition_files", len(fragments), len(fragments), "fragments")
        report("complete", "remap_partition_files", len(fragments), len(fragments), "fragments")
        report("start", "write_merged_metadata", 0, 1, "files")
        report("progress", "write_merged_metadata", 1, 1, "files")
        report("complete", "write_merged_metadata", 1, 1, "files")
        return None

    # ── distributed index builds: segments ────────────────────────────────────────────────────────

    def create_index_uncommitted(self, column, index_type, name: Optional[str] = None, metric: str = "L2",
                                 replace: bool = False, num_partitions: Optional[int] = None, ivf_centroids=None,
                                 pq_codebook=None, num_sub_vectors: Optional[int] = None, accelerator=None,
                                 index_cache_size: Optional[int] = None,
                                 shuffle_partition_batches: Optional[int] = None,
                                 shuffle_partition_concurrency: Optional[int] = None, ivf_centroids_file=None,
                                 precomputed_partition_dataset=None, storage_options=None, filter_nan: bool = True,
                                 train: bool = True, fragment_ids: Optional[List[int]] = None,
                                 index_uuid: Optional[str] = None, *,
                                 target_partition_size: Optional[int] = None, **kwargs) -> Index:
        """Build one segment of an index over `fragment_ids`, without committing it, and return its
        metadata (Lance's distributed build): commit the segments of all workers with
        ``commit_existing_index_segments``, after merging groups of them with
        ``merge_existing_index_segments`` if wanted. BTREE, BITMAP, LABEL_LIST, INVERTED, IVF_FLAT,
        IVF_PQ and IVF_HNSW_SQ. Vector segments that share `ivf_centroids` (and `pq_codebook`) share
        one model and can be merged."""
        kind = str(getattr(index_type, "index_type", index_type)).upper()
        if kind == "FTS":
            kind = "INVERTED"
        if isinstance(column, (list, tuple)):
            if len(column) != 1:
                raise unsupported("an index over more than one column")
            column = column[0]
        if isinstance(column, str):
            path = _resolve_path(self._data_schema, column)
            if path is not None:
                column = ".".join(path)
        scalar = kind in ("BTREE", "BITMAP", "LABEL_LIST", "ZONEMAP", "BLOOMFILTER", "NGRAM", "INVERTED")
        if scalar and fragment_ids is None:
            raise ValueError("create_index_uncommitted requires fragment_ids for distributed index build")
        if not scalar and kind not in self._VECTOR_INDEX_TYPES:
            raise unsupported(f"{kind} index segments")
        if not scalar and kind not in self._BUILDABLE_VECTOR_INDEX_TYPES:
            raise unsupported(f"{kind} indexes ({', '.join(self._BUILDABLE_VECTOR_INDEX_TYPES)} are supported)")
        for option, value in (("ivf_centroids_file", ivf_centroids_file), ("accelerator", accelerator),
                              ("precomputed_partition_dataset", precomputed_partition_dataset)):
            if value is not None:
                raise unsupported(f"create_index_uncommitted option {option}")
        uuid_bytes = _parse_index_uuid(index_uuid)
        params, vector, centroids, codebook = "", {}, None, None
        if kind == "INVERTED":
            params = self._inverted_params(dict(kwargs))
        elif scalar:
            kwargs.pop("progress_callback", None)
            if kwargs:
                raise unsupported(f"create_index_uncommitted options {sorted(kwargs)}")
        else:
            dim = self._vector_dimension(str(column))
            if kind in ("IVF_PQ", "IVF_HNSW_PQ") and num_sub_vectors is None and pq_codebook is None:
                raise ValueError("num_partitions and num_sub_vectors are required for IVF_PQ")
            if ivf_centroids is not None:
                centroids = _float32_matrix(ivf_centroids, dim)
                if num_partitions is not None and int(num_partitions) != len(centroids):
                    raise ValueError(f"ivf_centroids has {len(centroids)} centroids but num_partitions is "
                                     f"{num_partitions}")
                num_partitions = len(centroids)
            if pq_codebook is not None:
                if centroids is None:
                    raise ValueError("pq_codebook requires ivf_centroids")
                codebook = _float32_matrix(pq_codebook, dim)
            rabitq_model = kwargs.pop("rabitq_model", None)
            if rabitq_model is not None and kind != "IVF_RQ":
                raise ValueError(f"rabitq_model is for IVF_RQ indexes, not {kind}")
            vector = {"metric": str(metric).lower(), "num_partitions": num_partitions,
                      "target_partition_size": target_partition_size, "num_sub_vectors": num_sub_vectors,
                      "num_bits": kwargs.pop("num_bits", 5 if kind == "IVF_RQ" else 8),
                      "max_iters": kwargs.pop("max_iters", 50),
                      "sample_rate": kwargs.pop("sample_rate", 256), "seed": kwargs.pop("seed", None),
                      "m": kwargs.pop("m", 20), "ef_construction": kwargs.pop("ef_construction", 150),
                      "max_level": kwargs.pop("max_level", 7)}
            if kind == "IVF_RQ":
                if dim % 8:
                    raise ValueError("vector dimension must be divisible by 8 for IVF_RQ")
                vector["skip_transpose"] = bool(kwargs.pop("skip_transpose", False))
                if not 1 <= int(vector["num_bits"]) <= 9:
                    raise ValueError(f"Invalid user input: IVF_RQ num_bits must be in 1..=9, got {vector['num_bits']}")
                if rabitq_model is not None:
                    vector["rq_signs"] = _rq_signs(rabitq_model, dim, vector["num_bits"])
            for ignored in ("one_pass_ivfpq", "skip_transpose", "streaming_sample_rate", "streaming_coreset_rate",
                            "streaming_refine_passes", "progress", "progress_callback", "kmeans_redos"):
                kwargs.pop(ignored, None)
            if kwargs:
                raise unsupported(f"create_index_uncommitted options {sorted(kwargs)}")
        with _lance_errors():
            message = _nanolance._index_build_segment(
                self._uri, str(column), kind, name or "", self._version,
                None if fragment_ids is None else [int(f) for f in fragment_ids], uuid_bytes, params, vector,
                None if centroids is None else centroids.tobytes(), None if codebook is None else codebook.tobytes())
        return _index_of(message)

    def merge_existing_index_segments(self, segments: List[Index]) -> Index:
        """Merge a group of uncommitted segments (create_index_uncommitted) into one, uncommitted:
        a new segment over the union of their fragments. Vector segments must share their model."""
        messages = [_segment_message(self, s) for s in segments]
        with _lance_errors():
            message = _nanolance._index_merge_segments(self._uri, messages)
        return _index_of(message)

    def commit_existing_index_segments(self, index_name: str, column: str, segments) -> "LanceDataset":
        """Commit built segments as the logical index `index_name` on `column`, in one new version."""
        messages = [_segment_message(self, s) for s in segments]
        if isinstance(column, str):
            path = _resolve_path(self._data_schema, column)
            if path is not None:
                column = ".".join(path)
        with _lance_errors():
            _nanolance._index_commit_segments(self._uri, str(index_name), str(column), messages)
        self._refresh_latest("CreateIndex")
        return self

    def get_ivf_model(self, index_name: str):
        """The IVF model (centroids and distance type) of the vector index `index_name`, as an
        ``IvfModel``; from its first segment."""
        import json

        from nanolance.lance.indices.ivf import IvfModel

        segments = [i for i in self.list_indices() if i["name"] == index_name]
        if not segments:
            raise KeyError(f"Index {index_name} not found")
        directory = os.path.join(self._uri, "_indices", segments[0]["uuid"])
        with native():
            model = _nanolance._vector_index_model(directory)
        centroids = np.asarray(model["centroids"], dtype=np.float32)
        if centroids.size == 0:
            return None
        metric = json.loads(model["index_metadata"] or "{}").get("distance_type", "l2")
        return IvfModel(pa.FixedSizeListArray.from_arrays(pa.array(centroids.reshape(-1)), centroids.shape[1]),
                        metric)

    def _default_vector_index_for_column(self, column: str) -> str:
        field = self._field(column)
        ids = {f["id"]: f for f in _nanolance._ds_fields(self._uri, self._version)}
        target = next((i for i, f in ids.items() if f["name"] == (field.name if field else None)), None)
        for index in self.describe_indices():
            if target in index.fields and str(index.index_type).startswith("IVF"):
                return index.name
        raise KeyError(f"No IVF index for column '{column}'")

    def centroids(self, *, index_name: Optional[str] = None, column: Optional[str] = None):
        """The IVF centroids of a vector index, by name or by its column."""
        if index_name is None:
            if column is None:
                raise ValueError("Must provide 'index_name' or 'column'.")
            index_name = self._default_vector_index_for_column(column)
        ivf = self.get_ivf_model(index_name)
        return None if ivf is None else ivf.centroids

    def _vector_dimension(self, column: str) -> int:
        field = self._field(column)
        if field is None:
            raise KeyError(f"{column} not found in schema")
        storage = getattr(field.type, "storage_type", field.type)
        if not _is_vector_column(storage):
            raise TypeError(f"Vector column {column} must be FixedSizeListArray 1-dimensional "
                            f"FixedShapeTensorArray, got {field.type}")
        if pa.types.is_list(storage):  # a multivector column: the dimension of its vectors
            storage = storage.value_type
        return storage.list_size

    def _field(self, column: str) -> Optional[pa.Field]:
        path = _resolve_path(self._data_schema, column)
        if path is None:
            return None
        field = self._data_schema.field(path[0])
        for part in path[1:]:
            field = field.type.field(part)
        return field

    _VECTOR_INDEX_TYPES = ["IVF_FLAT", "IVF_PQ", "IVF_SQ", "IVF_HNSW_FLAT", "IVF_HNSW_PQ", "IVF_HNSW_SQ", "IVF_RQ"]
    # The kinds nanolance builds (create_index, create_index_uncommitted).
    _BUILDABLE_VECTOR_INDEX_TYPES = ("IVF_FLAT", "IVF_PQ", "IVF_SQ", "IVF_RQ", "IVF_HNSW_FLAT", "IVF_HNSW_PQ",
                                     "IVF_HNSW_SQ")

    @index_build
    def create_index(self, column, index_type: str, name: Optional[str] = None, metric: str = "L2",
                     replace: bool = False, num_partitions: Optional[int] = None, ivf_centroids=None,
                     pq_codebook=None, num_sub_vectors: Optional[int] = None, accelerator=None,
                     index_cache_size: Optional[int] = None, shuffle_partition_batches: Optional[int] = None,
                     shuffle_partition_concurrency: Optional[int] = None, ivf_centroids_file=None,
                     precomputed_partition_dataset=None, storage_options=None, filter_nan: bool = True,
                     train: bool = True, fragment_ids=None, index_uuid=None, *,
                     target_partition_size: Optional[int] = None, **kwargs) -> "LanceDataset":
        """Build an index on `column`, in Lance's format. IVF_FLAT, IVF_SQ, IVF_PQ, IVF_RQ, IVF_HNSW_FLAT, IVF_HNSW_PQ and
        IVF_HNSW_SQ vector indexes (pylance and LanceDB search them as their own); scalar index types go to
        create_scalar_index. IVF_RQ takes num_bits (1 to 9, default 5) and skip_transpose."""
        kind = str(index_type).upper()
        if isinstance(column, (list, tuple)):
            if len(column) != 1:
                raise unsupported("an index over more than one column")
            column = column[0]
        if not kind.startswith("IVF") and kind not in ("VECTOR",):
            return self.create_scalar_index(column, kind, name, replace=replace, **kwargs)
        if kind not in self._VECTOR_INDEX_TYPES:
            raise NotImplementedError(f"Only {self._VECTOR_INDEX_TYPES} index types supported. Got {index_type}")
        if kind not in self._BUILDABLE_VECTOR_INDEX_TYPES:
            raise unsupported(f"{kind} indexes ({', '.join(self._BUILDABLE_VECTOR_INDEX_TYPES)} are supported)")
        for option, value in (("ivf_centroids_file", ivf_centroids_file),
                              ("precomputed_partition_dataset", precomputed_partition_dataset),
                              ("fragment_ids", fragment_ids), ("index_uuid", index_uuid)):
            if value is not None:
                raise unsupported(f"create_index option {option}")
        # pylance 12 refuses an untrained vector index (and IVF_RQ over an empty table); pylance 15 records it
        # as a definition without files, which optimize trains once the table has the vectors.
        lance15 = _nanolance.get_compat() == "lance15"
        if not lance15 and (not train or (kind == "IVF_RQ" and self.count_rows() == 0)):
            raise NotImplementedError(
                f"Not supported: Creating empty vector indices with train=False is not yet implemented. "
                f"Index '{name or f'{column}_idx'}' for column '{column}' cannot be created without training.")
        if accelerator is not None:
            if kind in ("IVF_PQ", "IVF_HNSW_PQ"):
                raise unsupported(f"create_index(accelerator=) for {kind} (nanolance builds on the CPU)")
            LOGGER.warning("Index type %s does not support GPU acceleration; falling back to CPU", kind)
        index_file_version = kwargs.pop("index_file_version", "V3")
        if str(getattr(index_file_version, "value", index_file_version)) != "V3":
            raise unsupported(f"create_index(index_file_version={index_file_version!r}) (V3 is written)")
        progress_callback = kwargs.pop("progress_callback", None)
        skip_transpose = bool(kwargs.pop("skip_transpose", False))
        if kind in ("IVF_PQ", "IVF_HNSW_PQ") and num_sub_vectors is None:
            raise ValueError(f"num_partitions and num_sub_vectors are required for {kind}")
        if kind == "IVF_RQ" and self._vector_dimension(str(column)) % 8:
            raise ValueError("vector dimension must be divisible by 8 for IVF_RQ")
        if kind == "IVF_RQ" and not 1 <= int(kwargs.get("num_bits", 5)) <= 9:
            raise ValueError(f"Invalid user input: IVF_RQ num_bits must be in 1..=9, got {kwargs.get('num_bits')}")
        num_bits = int(kwargs.pop("num_bits", 5 if kind == "IVF_RQ" else 8))
        max_iters = int(kwargs.pop("max_iters", 50))
        sample_rate = int(kwargs.pop("sample_rate", 256))
        seed = kwargs.pop("seed", None)
        hnsw_m = int(kwargs.pop("m", 20))
        ef_construction = int(kwargs.pop("ef_construction", 150))
        max_level = int(kwargs.pop("max_level", 7))
        for ignored in ("one_pass_ivfpq", "streaming_sample_rate", "streaming_coreset_rate",
                        "streaming_refine_passes", "progress", "kmeans_redos"):
            kwargs.pop(ignored, None)
        if kwargs:
            raise unsupported(f"create_index options {sorted(kwargs)}")
        field = next((f for f in self._data_schema if f.name == str(column)), None)
        if field is not None:
            storage = getattr(field.type, "storage_type", field.type)
            if not _is_vector_column(storage):
                raise TypeError(f"Vector column {column} must be FixedSizeListArray 1-dimensional "
                                f"FixedShapeTensorArray, got {field.type}")
        centroids_bytes = codebook_bytes = None
        if ivf_centroids is not None:
            centroids = _float32_matrix(ivf_centroids, self._vector_dimension(str(column)))
            if num_partitions is not None and int(num_partitions) != len(centroids):
                raise ValueError(f"ivf_centroids has {len(centroids)} centroids but num_partitions is "
                                 f"{num_partitions}")
            num_partitions = len(centroids)
            centroids_bytes = centroids.tobytes()
        if pq_codebook is not None:
            if centroids_bytes is None:
                raise ValueError("pq_codebook requires ivf_centroids")
            dim = self._vector_dimension(str(column))
            subs = 0 if num_sub_vectors is None else int(num_sub_vectors)
            book = pq_codebook.to_numpy_ndarray() if hasattr(pq_codebook, "to_numpy_ndarray") else np.asarray(pq_codebook)
            want = (subs, 2 ** int(num_bits), dim // subs if subs else 0)
            if subs == 0 or dim % subs or tuple(book.shape) != want:
                raise ValueError(f"pq_codebook must be (sub_vectors, {2 ** int(num_bits)}, dim) for "
                                 f"num_bits={num_bits}, got {tuple(book.shape)}")
            codebook_bytes = np.ascontiguousarray(book, dtype=np.float32).tobytes()
        native_progress = None
        callback_errors: list = []
        if progress_callback is not None:
            from nanolance.lance.progress import IndexProgress

            events = ("start", "progress", "complete")

            def native_progress(event, stage, total, unit, completed):
                try:
                    progress_callback(IndexProgress(events[event], stage, completed, total or None, unit or None))
                except BaseException as exc:
                    callback_errors.append(exc)  # the build stops; the callback's error is raised as is
                    raise
        try:
            with _lance_errors():
                _nanolance._ds_create_vector_index(
                    self._uri, str(column), kind, name or "", str(metric).lower(), bool(replace),
                    None if num_partitions is None else int(num_partitions),
                    None if target_partition_size is None else int(target_partition_size),
                    0 if num_sub_vectors is None else int(num_sub_vectors), num_bits, max_iters, sample_rate,
                    None if seed is None else int(seed), hnsw_m, ef_construction, max_level,
                    centroids_bytes, codebook_bytes, skip_transpose, self._version, native_progress,
                    bool(train) or not lance15)
        except Exception:
            if callback_errors:
                raise callback_errors[0] from None
            raise
        self._refresh_latest("CreateIndex")
        return self

    def drop_index(self, name: str) -> None:
        if not any(i["name"] == str(name) for i in self.list_indices()):
            raise RuntimeError(f"Lance index not found: name={name}")  # pylance's error for a missing name
        with native():
            _nanolance._ds_drop_index(self._uri, str(name))
        self._refresh_latest("CreateIndex")

    def _raw_indices(self) -> list:
        # A version's indexes never change (a new index is a new version): read them once per version.
        key = (self._uri, self._version)
        cached = getattr(self, "_raw_indices_cache", None)
        if cached is None or cached[0] != key:
            with native():
                cached = (key, _nanolance._ds_list_indices(self._uri, self._version))
            self._raw_indices_cache = cached
        return cached[1]

    def list_indices(self) -> List[Dict[str, Any]]:
        indices = self._raw_indices()
        return [{"name": i["name"], "type": i["type"], "uuid": i["uuid"], "fields": list(i["fields"]),
                 "version": i["dataset_version"], "fragment_ids": set(i["fragment_ids"]), "base_id": i["base_id"]}
                for i in indices]

    @property
    def has_index(self) -> bool:
        return bool(self.list_indices())

    @staticmethod
    def _inverted_details(raw: bytes) -> dict:
        """An INVERTED index's InvertedIndexDetails (lance's index_old.proto) as pylance reports them:
        absent optional fields are None, and language is the name, not its JSON string."""
        import json

        def proto_fields(raw):
            fields, pos = {}, 0

            def varint(at):
                value, shift = 0, 0
                while True:
                    byte = raw[at]
                    value |= (byte & 0x7F) << shift
                    at += 1
                    shift += 7
                    if byte < 0x80:
                        return value, at

            while pos < len(raw):
                key, pos = varint(pos)
                wire = key & 7
                if wire == 0:
                    fields[key >> 3], pos = varint(pos)
                elif wire == 2:
                    size, pos = varint(pos)
                    fields[key >> 3], pos = raw[pos:pos + size], pos + size
                else:
                    raise ValueError("malformed InvertedIndexDetails")
            return fields

        fields = proto_fields(raw)
        code = proto_fields(fields[13]) if 13 in fields else {}
        is_code = fields.get(1, b"").decode() == "code"

        def config_flag(number, default):
            return bool(code[number]) if number in code else default

        def text(number):
            return fields[number].decode() if number in fields else None

        language = text(2)
        try:
            language = json.loads(language) if language is not None else None
        except ValueError:
            pass
        return {
            "lance_tokenizer": None,
            "base_tokenizer": text(1),
            "language": language,
            "with_position": bool(fields.get(3, 0)),
            "max_token_length": fields.get(4),
            "lower_case": bool(fields.get(5, 0)),
            "stem": bool(fields.get(6, 0)),
            "remove_stop_words": bool(fields.get(7, 0)),
            "ascii_folding": bool(fields.get(8, 0)),
            "min_ngram_length": fields.get(9, 0),
            "max_ngram_length": fields.get(10, 0),
            "prefix_only": bool(fields.get(11, 0)),
            "split_identifiers": config_flag(1, False),
            "split_on_numerics": config_flag(2, is_code),
            "preserve_original": config_flag(3, is_code),
            "index_operators": config_flag(4, False),
            "document_granularity": {0: "row", 1: "list_element"}.get(fields.get(14, 0)),
            "block_size": fields.get(12, 128),  # absent: an index that predates the field (block 128)
            "custom_stop_words": None,  # InvertedIndexDetails does not hold them (index_old.proto)
        }

    def _index_details(self, index: dict) -> dict:
        """What an index's build recorded, as pylance reads it from the manifest: a vector index's metric,
        partition size, HNSW and compression settings and runtime hints, an INVERTED index's analyzer
        settings; {} for the other index types."""
        if index["type_url"] == "/lance.table.InvertedIndexDetails":
            return self._inverted_details(bytes(index["details"]))
        if index["type_url"] == "/lance.index.pb.JsonIndexDetails":
            return _json_index_details(bytes(index["details"]))
        if index["type_url"] != "/lance.index.pb.VectorIndexDetails":
            return {}
        details = _vector_index_details(bytes(index["details"]))
        with native():
            hints = _nanolance._vector_index_runtime_hints(index["details"])
        if hints:
            details["runtime_hints"] = dict(hints)
        return details

    def remap_row_addrs(self, row_addrs) -> Optional[pa.Array]:
        """Row addresses from before a deferred-remap compaction, followed to where those rows are now
        (null for a row the compaction dropped). None when the dataset has no fragment-reuse index."""
        addresses = pa.array(row_addrs, pa.uint64()).to_pylist() if not isinstance(row_addrs, pa.Array) else \
            row_addrs.cast(pa.uint64()).to_pylist()
        with native():
            mapped = _nanolance._ds_remap_row_addrs(self.uri, self._version, addresses)
        return None if mapped is None else pa.array(mapped, pa.uint64())

    def describe_indices(self) -> List["IndexDescription"]:
        from datetime import timezone

        with native():
            indices = _nanolance._ds_list_indices(self._uri, self._version)
        by_name: Dict[str, List[dict]] = {}
        for i in indices:
            by_name.setdefault(i["name"], []).append(i)
        out = []
        for name, segments in by_name.items():
            first = segments[0]
            if name == _mem_wal.INDEX_NAME:
                # The MemWAL index has no size and covers no fragments; its creation time is UTC, as pylance's is.
                out.append(IndexDescription(
                    name=name, type_url=first["type_url"], index_type=first["type"], fields=[], field_names=[],
                    num_rows_indexed=0, total_size_bytes=None, details={},
                    segments=[IndexSegmentDescription(
                        uuid=s["uuid"], fragment_ids=set(), index_version=s["index_version"],
                        dataset_version_at_last_update=s["dataset_version"], size_bytes=None,
                        created_at=datetime.fromtimestamp(s["created_at"] / 1000, tz=timezone.utc)
                        if s["created_at"] else None, base_id=None, covering_fields=[]) for s in segments],
                ))
                continue
            out.append(IndexDescription(
                name=name, type_url=first["type_url"], index_type=first["type"] if first["type_url"] else "Unknown",
                fields=list(first["field_ids"]), field_names=list(first["fields"]),
                num_rows_indexed=sum(s["rows_indexed"] for s in segments),
                total_size_bytes=None if name == "__lance_frag_reuse" else sum(s["size_bytes"] for s in segments),
                details=self._index_details(first),
                segments=[IndexSegmentDescription(
                    uuid=s["uuid"], fragment_ids=set(s["fragment_ids"]), index_version=s["index_version"],
                    dataset_version_at_last_update=s["dataset_version"], size_bytes=s["size_bytes"],
                    created_at=datetime.fromtimestamp(s["created_at"] / 1000) if s["created_at"] else None,
                    base_id=None, covering_fields=list(first["field_ids"])) for s in segments],
            ))
        return out

    def initialize_mem_wal(self, *, maintained_indexes: Optional[List[str]] = None,
                           bucket_column: Optional[str] = None, num_buckets: Optional[int] = None,
                           identity_column: Optional[str] = None, unsharded: bool = False,
                           durable_write: Optional[bool] = None, max_wal_buffer_size: Optional[int] = None,
                           max_wal_flush_interval_ms: Optional[int] = None,
                           max_memtable_size: Optional[int] = None, max_memtable_rows: Optional[int] = None,
                           max_memtable_batches: Optional[int] = None,
                           max_unflushed_memtable_bytes: Optional[int] = None,
                           manifest_scan_batch_size: Optional[int] = None,
                           backpressure_log_interval_ms: Optional[int] = None,
                           stats_log_interval_ms: Optional[int] = None,
                           hnsw_params: Optional[Dict[str, Dict[str, int]]] = None) -> None:
        """Initialize MemWAL on this dataset.

        Must be called once before any calls to `mem_wal_writer`. Append-only
        tables may omit primary-key metadata; primary keys are only required
        for primary-key lookup and last-write-wins deduplication workflows.

        At most one sharding mode may be selected: bucket sharding
        (``bucket_column`` + ``num_buckets``), identity sharding
        (``identity_column``), or ``unsharded``. With none selected, shards are
        managed manually by passing shard IDs to `mem_wal_writer`.

        Any writer-configuration keyword arguments (``durable_write``,
        ``max_memtable_size``, ``max_wal_flush_interval_ms``, etc. -- the same
        knobs accepted by `mem_wal_writer`) are recorded as the default
        `~lance.mem_wal.ShardWriter` configuration in the MemWAL index, so
        every writer starts from the same defaults.

        Parameters
        ----------
        maintained_indexes : list of str, optional
            Names of existing indexes to keep updated as data is written
            through the MemWAL. Must reference indexes that already exist.
        hnsw_params : dict, optional
            Per-index HNSW build-parameter overrides recorded as writer-config
            defaults, keyed by maintained vector index name. Each value is a dict
            with any of ``num_edges`` (graph degree; level 0 keeps
            ``2 * num_edges``, equivalent to FAISS's ``M``), ``ef_construction``,
            and ``max_level``. Without an override an index uses the default
            parameters. These are writer config -- they affect the MemTable a
            writer builds and may be overridden per-writer in
            :meth:`mem_wal_writer`.
        bucket_column : str, optional
            With ``num_buckets``, hash-bucket writes by this scalar column.
        num_buckets : int, optional
            Number of hash buckets (shards). Required with ``bucket_column``.
        identity_column : str, optional
            Shard by the raw value of this scalar column.
        unsharded : bool, default False
            Route every write to a single shard.

        Raises
        ------
        IOError
            - An entry in *maintained_indexes* does not exist on the dataset.
            - MemWAL has already been initialized on this dataset.
        ValueError
            More than one sharding mode was selected, or bucket sharding was
            given only one of ``bucket_column`` / ``num_buckets``.
        """
        _mem_wal.initialize(
            self, maintained_indexes=maintained_indexes, bucket_column=bucket_column, num_buckets=num_buckets,
            identity_column=identity_column, unsharded=unsharded, durable_write=durable_write,
            max_wal_buffer_size=max_wal_buffer_size, max_wal_flush_interval_ms=max_wal_flush_interval_ms,
            max_memtable_size=max_memtable_size, max_memtable_rows=max_memtable_rows,
            max_memtable_batches=max_memtable_batches, max_unflushed_memtable_bytes=max_unflushed_memtable_bytes,
            manifest_scan_batch_size=manifest_scan_batch_size,
            backpressure_log_interval_ms=backpressure_log_interval_ms,
            stats_log_interval_ms=stats_log_interval_ms, hnsw_params=hnsw_params)

    def mem_wal_index_details(self) -> Optional[dict]:
        """Return the MemWAL index details, or ``None`` if not initialized.

        Returns
        -------
        dict or None
            A dict with ``num_shards``, ``maintained_indexes``,
            ``writer_config_defaults``, and ``sharding_specs``, or ``None`` when
            MemWAL has not been initialized on this dataset.
        """
        return _mem_wal.index_details(self)

    @property
    def optimize(self) -> "DatasetOptimizer":
        return DatasetOptimizer(self)

    def read_transaction(self, version: int) -> Optional["Transaction"]:
        """The transaction that made ``version``: its transaction file, or the inline one in its manifest
        (pylance 12 writes both); None without one."""
        from nanolance.lance._transactions import decode_transaction

        with native():
            data = _nanolance._ds_transaction(self._uri, int(version))
        return None if data is None else decode_transaction(data)

    def migrate_manifest_paths_v2(self) -> None:
        """Rename the V1 manifest names (``{version}.manifest``) to the V2 names pylance's default writes
        (20 digits), as Lance's migrate_manifest_paths_v2 does. The dataset moves to its latest version."""
        refuse_object_store_write(self._uri, "migrate manifest paths")
        with native():
            _nanolance._ds_migrate_manifest_paths_v2(self._uri)
        self._refresh_latest("MigrateManifestPaths")

    def delta(self, compared_against: Optional[int] = None, *, begin_version: Optional[int] = None,
              end_version: Optional[int] = None) -> DatasetDelta:
        """The differences from ``compared_against`` (or ``begin_version``) to ``end_version`` (default this
        version), as pylance's: rows inserted, updated and deleted, and the transactions in between."""
        latest = self._version
        if _nanolance.get_compat() == "lance15":
            from nanolance.lance.delta import Lance15Delta, lance15_range

            as_version = lambda v: None if v is None else _delta_version(v)  # noqa: E731
            begin, end = lance15_range(latest, as_version(compared_against), as_version(begin_version),
                                       as_version(end_version))
            return Lance15Delta(self, begin, end)
        if compared_against is not None:
            begin, end = _delta_version(compared_against), latest
            if begin > latest:
                raise ValueError(f"Version not found error: Can not find version {latest + 1}, "
                                 "please check if it has been cleanup.")
        elif begin_version or end_version:
            if not (begin_version and end_version):
                raise ValueError("Invalid user input: Must specify both with_begin_version and with_end_version")
            begin, end = _delta_version(begin_version), _delta_version(end_version)
            if begin < end and end > latest:
                raise ValueError(f"Version not found error: Can not find version {latest + 1}, "
                                 "please check if it has been cleanup.")
        else:
            raise ValueError("Invalid user input: Must specify either compared_against_version or both "
                             "with_begin_version and with_end_version")
        older = self if begin == latest else LanceDataset(self._uri, version=begin, storage_options=self._storage_options)
        newer = self if end == latest else LanceDataset(self._uri, version=end, storage_options=self._storage_options)
        return DatasetDelta(older, newer)

    def validate(self) -> None:
        """Check the manifest against itself and the files, as Lance's validate does: fragment ids
        unique and ascending, no field in two files of a fragment, every data file as long as its
        fragment, index segments unique and not overlapping."""
        path = self._uri
        fragments = self._info["fragments"]
        ids = [f["id"] for f in fragments]
        for i in sorted(set(ids)):
            if ids.count(i) > 1:
                raise OSError(f"LanceError(IO): Duplicate fragment id {i} found in dataset {path!r}")
        for prev, cur in zip(ids, ids[1:]):
            if cur < prev:
                raise OSError("LanceError(IO): Fragment ids are not sorted in increasing fragment-id order. "
                              f"Found {cur} after {prev} in dataset {path!r}")
        for f in fragments:
            seen = set()
            lengths = []
            for file in f["files"]:
                for field_id in file["fields"]:
                    if field_id == -2:
                        continue  # a tombstone
                    if field_id in seen:
                        raise OSError(f"LanceError(IO): Field id {field_id} is duplicated in fragment {f['id']}")
                    seen.add(field_id)
                with native():
                    data_dir = _base_data_dir(path, self._info["base_paths"], file.get("base_id"))
                    lengths.append(int(_nanolance._file_info(os.path.join(data_dir, file["path"]))[0]))
            for file, n in zip(f["files"], lengths):
                if n != lengths[0]:
                    raise OSError(f"LanceError(IO): data file has incorrect length. Expected: {lengths[0]} "
                                  f"Got: {n}")
            if lengths and lengths[0] != f["physical_rows"]:
                raise OSError("LanceError(IO): Fragment metadata has incorrect physical_rows. "
                              f"Actual: {lengths[0]} Metadata: {f['physical_rows']}")
        with native():
            indices = _nanolance._ds_list_indices(self._uri, self._version)
        uuids = [i["uuid"] for i in indices]
        for u in sorted(set(uuids)):
            if uuids.count(u) > 1:
                raise OSError(f"LanceError(IO): Duplicate index id {u} found in dataset {path!r}")
        by_name: Dict[str, List[set]] = {}
        for i in indices:
            by_name.setdefault(i["name"], []).append(set(i["fragment_ids"]))
        bad = []
        for name, covers in by_name.items():
            overlap = set()
            for a in range(len(covers)):
                for b in range(a + 1, len(covers)):
                    overlap |= covers[a] & covers[b]
            if overlap:
                bad.append((name, sorted(overlap)))
        if bad:
            message = "Overlapping fragments detected in dataset."
            for name, frags in bad:
                message += f"\nIndex {name!r} has overlapping fragments: {frags}"
            raise OSError(f"LanceError(IO): {message}")

    def get_transactions(self, recent_transactions: int = 10) -> List[Optional["Transaction"]]:
        """The transactions of this version and those before it, newest first (None where a version
        has no transaction file)."""
        out = []
        version = self._version
        while version >= 1 and len(out) < int(recent_transactions):
            try:
                out.append(self.read_transaction(version))
            except OSError:
                break  # cleaned up
            version -= 1
        return out

    @property
    def lance_schema(self) -> "LanceSchema":
        """The schema as Lance holds it: field ids, parents, logical types, metadata."""
        from nanolance.lance.schema import LanceSchema

        with native():
            fields = _nanolance._ds_fields(self._uri, self._version)
            messages, _ = _nanolance._ds_field_messages(self._uri, self._version)
        metadata = {k.decode(): v.decode(errors="replace") for k, v in self._info["schema_metadata"].items()}
        return LanceSchema(fields, metadata, self.schema, list(messages))

    def update_field_metadata(self, field_updates: Dict[str, Dict[str, Optional[str]]], *,
                              replace: bool = False) -> None:
        """Set (a value) or remove (None) metadata keys of fields named by path; with ``replace``, a
        field's metadata becomes exactly the keys given a value."""
        if not isinstance(field_updates, dict):
            raise TypeError(f"argument 'field_updates': '{type(field_updates).__name__}' object cannot be "
                            "converted to 'PyDict'")
        schema = self.lance_schema
        by_id = {}
        for path, values in field_updates.items():
            if not isinstance(path, str):
                raise TypeError(f"argument 'field_updates': '{type(path).__name__}' object is not an "
                                "instance of 'str'")
            entries = []
            for k, v in dict(values).items():
                for x in (k,) if v is None else (k, v):
                    if not isinstance(x, str):
                        raise TypeError(f"argument 'field_updates': '{type(x).__name__}' object is not an "
                                        "instance of 'str'")
                entries.append((k, v))
            field = schema.field(path)
            if field is None:
                names = []

                def walk(fields, prefix):
                    for f in fields:
                        names.append(prefix + f.name())
                        walk(f.children(), prefix + f.name() + ".")

                walk(schema.fields(), "")
                raise OSError(f"Field '{path}' not found.\nAvailable fields: {names}")
            by_id[field.id()] = entries
        with native():
            _nanolance._ds_update_field_metadata(self._uri, by_id, bool(replace))
        self._refresh_latest("UpdateConfig")

    @property
    def stats(self) -> "LanceStats":
        return LanceStats(self)

    def index_statistics(self, index_name: str) -> str:
        """The statistics of an index as Lance reports them (a JSON string; stats.index_stats parses it)."""
        import json

        return json.dumps(_index_statistics(self, index_name))

    @staticmethod
    def commit(base_uri, operation, read_version: Optional[int] = None, commit_lock=None,
               storage_options=None, enable_v2_manifest_paths=None, detached: bool = False, max_retries: int = 20,
               *, commit_message: Optional[str] = None, enable_stable_row_ids: Optional[bool] = None,
               namespace_client=None, table_id=None, namespace_client_managed_versioning: bool = False,
               base_store_params=None, commit_timeout=None, **kwargs) -> "LanceDataset":
        """Publish a hand-built operation (or Transaction) as the dataset's next version: the last
        step of a distributed write, whose workers wrote their files with ``write_fragments`` /
        ``LanceFragment.create`` and friends. Checked first against what was committed since
        ``read_version``, as Lance checks it (a conflict raises ``lance.commit.CommitConflictError``)."""
        if isinstance(base_uri, Path):
            base_uri = str(base_uri)
        elif isinstance(base_uri, LanceDataset):
            base_uri = base_uri.uri
        elif not isinstance(base_uri, str):
            raise TypeError(f"base_uri must be str, Path, or LanceDataset, got {type(base_uri)}")
        if commit_lock and not callable(commit_lock):
            raise TypeError(f"commit_lock must be a function, got {type(commit_lock)}")
        _register_storage(base_uri, storage_options)
        if (isinstance(operation, LanceOperation.BaseOperation) and read_version is None
                and not isinstance(operation, (LanceOperation.Overwrite, LanceOperation.Restore))):
            raise ValueError("read_version is required for all operations except Overwrite and Restore")
        properties: Dict[str, str] = {}
        if isinstance(operation, Transaction):
            if commit_message is not None:
                raise ValueError("commit_message is not supported when calling commit with a Transaction.  "
                                 "Set the message on the transaction properties instead.")
            read_version = operation.read_version
            properties = {str(k): str(v) for k, v in (operation.transaction_properties or {}).items()}
            if getattr(operation, "tag", None) is not None:
                raise unsupported("a transaction tag (Transaction.tag)")
            operation = operation.operation
        elif isinstance(operation, LanceOperation.BaseOperation):
            if commit_message is not None:
                properties[LANCE_COMMIT_MESSAGE_KEY] = str(commit_message)
        else:
            raise TypeError("operation must be a LanceOperation.BaseOperation or Transaction, "
                            f"got {type(operation)}")
        if (namespace_client is None) != (table_id is None):
            raise ValueError("Both 'namespace_client' and 'table_id' must be provided together.")
        from nanolance.lance._transactions import encode_operation

        timeout = None
        if commit_timeout is not None:
            seconds = commit_timeout.total_seconds() if hasattr(commit_timeout, "total_seconds") \
                else float(commit_timeout)
            if seconds < 0:
                raise ValueError("Cannot convert negative timedelta to a duration")
            if seconds == 0:
                raise OSError("Invalid user input: commit_timeout must be a non-zero duration")
            timeout = seconds
        path = _path_of(base_uri)
        if detached:
            if _exists(path) and not _uses_v2_manifest_paths(path):
                raise OSError("Not supported: detached commits cannot be used with v1 manifest paths")
            if read_version is None or not _exists(path):
                raise OSError("Invalid user input: a detached commit needs a dataset and a read version")
            field, message = encode_operation(operation)
            with native():
                version = _nanolance._ds_commit_hand_built(path, field, message, int(read_version),
                                                           int(read_version), properties, True,
                                                           bool(enable_stable_row_ids))
            _native_log.committed(_display_uri(base_uri, path), read_version=int(read_version),
                                  committed_version=int(version), operation=type(operation).__name__,
                                  detached=True)
            with _native_log.quiet():
                return LanceDataset(path, version=int(version))
        if isinstance(operation, LanceOperation.CreateIndex):
            return LanceDataset._commit_create_index(path, operation)
        with _native_log.quiet():
            before = LanceDataset(path).version if _exists(path) else 0
        version = _commit_hand_built(path, operation, read_version, properties, int(max_retries), timeout,
                                     bool(enable_stable_row_ids))
        _native_log.new_versions(_display_uri(base_uri, path), path, before, int(version),
                                 type(operation).__name__, read_version=read_version)
        with _native_log.quiet():
            ds = LanceDataset(path, version=version)
        if namespace_client is not None:
            ds._attach_namespace(namespace_client, table_id, namespace_client_managed_versioning)
            if namespace_client_managed_versioning:
                _report_versions(ds, before)
        return ds

    @staticmethod
    def commit_batch(dest, transactions, commit_lock=None, storage_options=None, enable_v2_manifest_paths=None,
                     detached: bool = False, max_retries: int = 20, base_store_params=None,
                     commit_timeout=None) -> Dict[str, Any]:
        """Commit several Append transactions as one: {"dataset": the new version, "merged": the
        transaction committed}."""
        if isinstance(dest, Path):
            dest = str(dest)
        elif isinstance(dest, LanceDataset):
            dest = dest.uri
        elif not isinstance(dest, str):
            raise TypeError(f"base_uri must be str, Path, or LanceDataset, got {type(dest)}")
        if commit_lock and not callable(commit_lock):
            raise TypeError(f"commit_lock must be a function, got {type(commit_lock)}")
        _register_storage(dest, storage_options)
        transactions = list(transactions)
        if not transactions:
            raise ValueError("Invalid user input: commit_batch needs at least one transaction")
        fragments: List[FragmentMetadata] = []
        properties: Dict[str, str] = {}
        for txn in transactions:
            if not isinstance(txn.operation, LanceOperation.Append):
                raise unsupported(f"commit_batch of {type(txn.operation).__name__} (only Append transactions)")
            fragments.extend(txn.operation.fragments)
            properties.update(txn.transaction_properties or {})
        read_version = min(txn.read_version for txn in transactions)
        merged = Transaction(read_version, LanceOperation.Append(fragments), transaction_properties=properties)
        ds = LanceDataset.commit(dest, merged, detached=detached, max_retries=max_retries)
        return {"dataset": ds, "merged": merged}

    @staticmethod
    def _commit_create_index(uri: str, operation) -> "LanceDataset":
        """A CreateIndex: its new segments become the index they name, replacing the segments of that
        name they cover (the last step of a distributed index build)."""
        if operation.removed_indices:
            raise unsupported("CreateIndex with removed_indices (the new segments replace those they cover)")
        names = {index.name for index in operation.new_indices}
        if len(names) != 1:
            raise unsupported("CreateIndex of more than one index name")
        for index in operation.new_indices:
            _check_covering_fields(index)
        ds = LanceDataset(uri)
        fields = {f["id"]: f for f in _nanolance._ds_fields(ds._uri, ds._version)}
        first = operation.new_indices[0]
        field = fields.get(first.fields[0]) if first.fields else None
        if field is None:
            raise ValueError(f"CreateIndex: index {first.name} names no field of the dataset")
        column = ""
        while field is not None:
            column = field["name"] + ("." + column if column else "")
            field = fields.get(field["parent_id"])
        return ds.commit_existing_index_segments(first.name, column, operation.new_indices)

    # ── not supported ─────────────────────────────────────────────────────────────────────────────

    def __getattr__(self, name: str):
        known = {
            "create_index", "mem_wal_writer", "prewarm_mem_wal", "list_mem_wal_latest_shard_ids",
            "create_branch", "sql",
            "join",
            "prewarm_index",
        }
        if name in known:
            raise unsupported(f"LanceDataset.{name}")
        raise AttributeError(name)


def _check_covering_fields(index) -> None:
    """A CreateIndex's covering fields, checked at commit as pylance does (its Index is a plain dataclass).
    Lance 12 keeps them as the trailing entries of the fields (validate_covering_fields). Lance 15 keeps keys
    and covering fields apart (flag 13) and checks only that no covering field repeats and that some key is
    named."""
    covering = list(index.covering_fields or [])
    if not covering:
        return
    fields = list(index.fields)
    name = index.name
    repeated = next((f for i, f in enumerate(covering) if f in covering[:i]), None)
    if _nanolance.get_compat() == "lance15":
        if repeated is not None:
            raise OSError(f"Invalid user input: index '{name}' declares covering field {repeated} more than once "
                          f"in {covering}")
        if not fields:
            raise OSError(f"Invalid user input: index '{name}' declares covering fields {covering} but no fields; "
                          f"at least one field must remain indexed")
        return
    stray = [field for field in covering if field not in fields]
    if stray:
        raise OSError(f"Invalid user input: index '{name}' declares covering fields {covering} but {stray} "
                      f"are not among its fields {fields}")
    if repeated is not None:
        raise OSError(f"Invalid user input: index '{name}' declares covering field {repeated} more than once in "
                      f"{covering}")
    if len(covering) >= len(fields):
        raise OSError(f"Invalid user input: index '{name}' declares covering fields {covering} but its fields "
                      f"are {fields}; at least one field must remain indexed")
    if fields[len(fields) - len(covering):] != covering:
        raise OSError(f"Invalid user input: index '{name}' declares covering fields {covering} which are not the "
                      f"trailing entries of {fields}; covering fields must come last")

def _delta_version(version) -> int:
    """A version number for delta: a u64, so a negative one is pylance's OverflowError."""
    if version < 0:
        raise OverflowError("can't convert negative int to unsigned")
    return int(version)


def _field(obj, name: str):
    """A field of a namespace response, a model or the dict some namespaces return."""
    return obj.get(name) if isinstance(obj, dict) else getattr(obj, name, None)


def _report_versions(ds: "LanceDataset", before: int) -> None:
    """Publish versions ``before + 1 .. ds.version`` through the namespace that manages the table's
    versions: create_table_version of a staged copy of each manifest. nanolance has already written
    the manifest itself, atomically, so the namespace finds the version published with the same bytes
    and takes it as an idempotent retry (a namespace that keeps versions elsewhere records it)."""
    import uuid

    from nanolance.lance._namespace_dir import _store_path
    from lance_namespace import CreateTableVersionRequest

    for version in range(int(before) + 1, ds.version + 1):
        versions_dir = os.path.join(ds._uri, "_versions")
        name = f"{(1 << 64) - 1 - version:020d}.manifest"
        if not os.path.exists(os.path.join(versions_dir, name)):
            name = f"{version}.manifest"
        final = os.path.join(versions_dir, name)
        if not os.path.exists(final):
            continue
        staging = f"{final}-{uuid.uuid4()}"
        with open(final, "rb") as src, open(staging, "wb") as dst:
            data = src.read()
            dst.write(data)
        try:
            ds._namespace_client.create_table_version(CreateTableVersionRequest(
                id=ds._table_id, version=version, manifest_path=_store_path(staging), manifest_size=len(data),
                naming_scheme="V2" if len(name) == 29 else "V1"))
        finally:
            if os.path.exists(staging):
                os.remove(staging)


def _uses_v2_manifest_paths(path: str) -> bool:
    names = os.listdir(os.path.join(path, "_versions"))
    return any(n.endswith(".manifest") and n[:-len(".manifest")].isdigit() and len(n[:-len(".manifest")]) == 20
               for n in names)


def _commit_hand_built(path: str, operation, read_version: Optional[int], properties: Dict[str, str],
                       max_retries: int, timeout: Optional[float] = None,
                       enable_stable_row_ids: bool = False) -> int:
    """Commit `operation` as Lance's commit_transaction does: check the transactions committed since
    `read_version` (a conflict raises CommitConflictError), apply it to the latest version, and try
    again when another writer takes that version first."""
    import random
    import time

    from nanolance.lance._transactions import conflict_with, encode_operation, operation_name
    from nanolance.lance.commit import CommitConflictError

    field, message = encode_operation(operation)
    name = operation_name(operation)
    strict = isinstance(operation, LanceOperation.Overwrite) and max_retries == 0
    attempts = max(max_retries, 1)
    base = 0
    started = time.monotonic()
    for attempt in range(attempts):
        if not _exists(path):
            base = 0
            if not isinstance(operation, LanceOperation.Overwrite):
                raise OSError(f"Invalid user input: Cannot apply operation {name} to non-existent dataset")
        else:
            with native():
                latest = int(_nanolance._ds_latest_version(path))
            since = latest if read_version is None or int(read_version) == 0 else int(read_version)
            if strict:
                base = since
            else:
                if since > latest:
                    raise ValueError(f"Version not found: {since}")
                reader = LanceDataset(path, version=latest)
                for version in range(since + 1, latest + 1):
                    txn = reader.read_transaction(version)
                    if txn is None:
                        raise OSError(f"Invalid user input: Transaction at version {version} does not have a "
                                      "transaction file, so this commit cannot be checked against it")
                    theirs = txn.operation
                    verdict = conflict_with(operation, theirs)
                    if verdict == "retryable":
                        raise CommitConflictError(
                            f"Retryable commit conflict for version {version}: This {name} transaction was "
                            f"preempted by concurrent transaction {operation_name(theirs)} at version {version}. "
                            "Please retry.", retryable=True)
                    if verdict == "incompatible":
                        raise CommitConflictError(
                            f"Incompatible transaction: This {name} transaction is incompatible with concurrent "
                            f"transaction {operation_name(theirs)} at version {version}.", retryable=False)
                base = latest
        try:
            with native():
                return int(_nanolance._ds_commit_hand_built(path, field, message, base, int(read_version or 0),
                                                            properties, False, enable_stable_row_ids))
        except Exception as exc:  # another writer took base + 1: check again and retry
            text = str(exc)
            if "commit conflict" not in text.lower():
                from nanolance.lance._errors import NotSupportedError

                if isinstance(exc, NotSupportedError):
                    raise
                raise OSError(text) from None  # pylance's commit raises its errors as IOError
            if strict or attempt + 1 >= attempts:
                break
            if timeout is not None and time.monotonic() - started > timeout:
                raise TimeoutError(f"Commit timed out after {timeout} seconds ({attempt + 1} attempts)")
            time.sleep(random.uniform(0.001, min(0.05, 0.001 * (2 ** min(attempt, 5)))))
    raise CommitConflictError(f"Commit conflict for version {base + 1}: Failed to commit the transaction after "
                              f"{max_retries} retries.", retryable=True)


def _format_duration(seconds: int) -> str:
    """Seconds as humantime's format_duration writes them ("14days", "1h 30m", "1s")."""
    if seconds <= 0:
        return "0s"
    parts = []
    for size, one, many in ((31557600, "year", "years"), (2630016, "month", "months"), (86400, "day", "days"),
                            (3600, "h", "h"), (60, "m", "m"), (1, "s", "s")):
        n, seconds = divmod(seconds, size)
        if n:
            parts.append(f"{n}{one if n == 1 else many}")
    return " ".join(parts)


def _parse_rfc3339(text: str) -> Optional[datetime]:
    """A tag's time ("2026-10-08T16:00:17.502516072Z"), to the microsecond, in UTC."""
    if not text:
        return None
    import re
    from datetime import timezone

    m = re.match(r"(\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2})(?:\.(\d+))?(Z|[+-]\d{2}:\d{2})$", text)
    if m is None:
        return None
    fraction = (m.group(2) or "")[:6].ljust(6, "0")
    out = datetime.fromisoformat(f"{m.group(1)}.{fraction}" + ("+00:00" if m.group(3) == "Z" else m.group(3)))
    return out.astimezone(timezone.utc)


@contextlib.contextmanager
def _ref_errors():
    """Tag, cleanup and drop errors raised as pylance raises them."""
    try:
        yield
    except RuntimeError as exc:
        text = str(exc)
        if text.startswith(("Ref ", "Version not found", "Invalid user input: Refusing to drop")):
            raise ValueError(text) from None
        if text.startswith(("Cleanup error", "Invalid user input", "Dataset at path")):
            raise OSError(text) from None
        from nanolance.lance._errors import translate

        raise translate(text) from None


@contextlib.contextmanager
def _branch_errors():
    """Branch errors as pylance raises them: a missing branch or version is a ValueError, a refused change an
    OSError (its ``Ref`` messages, and "already exists")."""
    try:
        yield
    except RuntimeError as exc:
        text = str(exc)
        if text.startswith(("Ref not found", "Version not found")):
            raise ValueError(text) from None
        if text.startswith("Ref "):
            raise OSError(text) from None
        from nanolance.lance._errors import translate

        raise translate(text) from None


@contextlib.contextmanager
def _clone_errors():
    """Clone errors as pylance raises them: a missing version, tag or branch and a target that already holds a
    dataset are OSErrors (not the ValueErrors of a missing branch)."""
    try:
        yield
    except RuntimeError as exc:
        text = str(exc)
        if "not found" in text or "already exists" in text:
            raise OSError(text) from None
        from nanolance.lance._errors import translate

        raise translate(text) from None


def _root_of(uri: str, branch: Optional[str]) -> str:
    """The dataset root a dataset at ``uri`` on ``branch`` sits in: its uri without ``tree/<branch>``."""
    if not branch:
        return uri
    suffix = os.path.join("tree", branch)
    if not uri.rstrip("/").endswith(suffix):
        raise OSError(f"Invalid user input: {uri} is not the location of branch {branch}")
    return uri.rstrip("/")[: -len(suffix)].rstrip("/")


def _branch_uri(root: str, branch: str) -> str:
    """Where a branch's versions live: ``<root>/tree/<branch>``, as pylance lays it out."""
    return os.path.join(root, "tree", branch)


def _existing_branch_uri(root: str, branch: str) -> str:
    """The location of ``branch``, which must exist: pylance's ValueError for one that does not."""
    uri = _branch_uri(root, branch)
    with native():
        names = {b["name"] for b in _nanolance._ds_branches(root)}
    if branch not in names:
        raise ValueError(f"Not found: {os.path.join(uri, '_versions')}")
    return uri


def _tag_target(root: str, name: str, error_type) -> Tuple[Optional[str], int]:
    """A tag's ``(branch, version)`` in the dataset at ``root``; branch None is main."""
    for tag in _nanolance._ds_tags(root):
        if tag["name"] == name:
            return tag["branch"], int(tag["version"])
    raise error_type(f"Ref not found error: tag {name} does not exist")


def _reference(ds: "LanceDataset", reference, unset: Tuple[Optional[str], int]) -> Tuple[Optional[str], int]:
    """A reference as ``(branch, version)``, branch None for main and version 0 for that branch's latest: an
    int is a version of this dataset's branch, a tag name is the tag's ``(branch, version)``, a
    ``(branch, version)`` tuple is as given (``"main"`` is main; ``None`` the latest). ``None`` itself is
    ``unset``."""
    if reference is None:
        return unset
    if isinstance(reference, str):
        return _tag_target(ds._root, reference, ValueError)
    if isinstance(reference, tuple):
        branch, number = reference
        branch = None if branch in (None, "main") else str(branch)
        return branch, 0 if number is None else int(number)
    return ds._branch, int(reference)


def _latest_of(root: str, branch: Optional[str]) -> int:
    """The latest version of ``branch`` (None: main) of the dataset at ``root``."""
    uri = _branch_uri(root, branch) if branch else root
    with native():
        return int(_nanolance._ds_info(uri, None)["version"])


class Branches:
    """Mirrors ``lance.dataset.Branches``: the branches of the dataset's root (``_refs/branches``)."""

    def __init__(self, dataset: "LanceDataset"):
        self._ds = dataset

    def _all(self):
        with _ref_errors():
            raw = _nanolance._ds_branches(self._ds._root)
        return [(b["name"], {"parent_branch": b["parent_branch"],
                             "branch_identifier": [(int(v), i) for v, i in b["branch_identifier"]],
                             "parent_version": int(b["parent_version"]), "create_at": int(b["create_at"]),
                             "manifest_size": int(b["manifest_size"]), "metadata": dict(b["metadata"])})
                for b in raw]

    def list(self) -> Dict[str, Dict[str, Any]]:
        return dict(self._all())

    def list_ordered(self, order: Optional[str] = None) -> List[Tuple[str, Dict[str, Any]]]:
        """By parent version, newest first (``order="desc"``, the default) or oldest first; then by name, as
        Lance orders them."""
        if order not in (None, "asc", "desc"):
            raise ValueError(f"Invalid order: {order}; expected 'asc' or 'desc'")
        branches = self._all()
        branches.sort(key=lambda b: b[0])
        branches.sort(key=lambda b: b[1]["parent_version"], reverse=order != "asc")
        return branches

    def delete(self, name: str) -> None:
        """Delete a branch and its versions. Refused (OSError) for main, for a branch another branch forks from, and
        for a branch a tag names."""
        with _branch_errors():
            _nanolance._ds_delete_branch(self._ds._root, str(name))

    def replace_metadata(self, name: str, metadata: Dict[str, str]) -> None:
        with _branch_errors():
            _nanolance._ds_replace_branch_metadata(self._ds._root, str(name),
                                                   {str(k): str(v) for k, v in metadata.items()})


class Tags:
    """Mirrors ``lance.dataset.Tags``: names for versions, kept by cleanup (``_refs/tags``, Lance's
    format: pylance sees nanolance's tags and nanolance pylance's)."""

    def __init__(self, dataset: "LanceDataset"):
        self._ds = dataset

    def _all(self):
        with _ref_errors():
            raw = _nanolance._ds_tags(self._ds._root)
        return [(t["name"], {"branch": t["branch"], "version": int(t["version"]),
                             "created_at": _parse_rfc3339(t["created_at"]),
                             "updated_at": _parse_rfc3339(t["updated_at"]),
                             "manifest_size": int(t["manifest_size"]), "metadata": dict(t["metadata"])})
                for t in raw]

    def list(self) -> Dict[str, Dict[str, Any]]:
        return dict(self._all())

    def list_ordered(self, order: Optional[str] = None) -> List[Tuple[str, Dict[str, Any]]]:
        """By version, newest first (``order="desc"``, the default) or oldest first; then by name."""
        if order not in (None, "asc", "desc"):
            raise ValueError(f"Invalid order: {order}; expected 'asc' or 'desc'")
        tags = self._all()
        tags.sort(key=lambda t: t[0])
        tags.sort(key=lambda t: t[1]["version"], reverse=order != "asc")
        return tags

    def get_version(self, tag: str) -> int:
        return _tag_target(self._ds._root, tag, ValueError)[1]

    def create(self, tag: str, reference=None) -> None:
        root = self._ds._root
        branch, version = _reference(self._ds, reference, (self._ds._branch, 0))
        with _ref_errors():
            _nanolance._ds_create_tag(root, str(tag), branch, version)

    def delete(self, tag: str) -> None:
        root = self._ds._root
        with _ref_errors():
            _nanolance._ds_delete_tag(root, str(tag))

    def update(self, tag: str, reference=None) -> None:
        root = self._ds._root
        branch, version = _reference(self._ds, reference, (self._ds._branch, 0))
        with _ref_errors():
            _nanolance._ds_update_tag(root, str(tag), branch, version)

    def replace_metadata(self, tag: str, metadata: Dict[str, str]) -> None:
        root = self._ds._root
        with _ref_errors():
            _nanolance._ds_replace_tag_metadata(root, str(tag), {str(k): str(v) for k, v in metadata.items()})


class CleanupStats:
    """Mirrors ``lance.dataset.CleanupStats``: what a cleanup removed."""

    def __init__(self, bytes_removed=0, old_versions=0, data_files_removed=0, transaction_files_removed=0,
                 index_files_removed=0, deletion_files_removed=0):
        self.bytes_removed = int(bytes_removed)
        self.old_versions = int(old_versions)
        self.data_files_removed = int(data_files_removed)
        self.transaction_files_removed = int(transaction_files_removed)
        self.index_files_removed = int(index_files_removed)
        self.deletion_files_removed = int(deletion_files_removed)

    def __repr__(self) -> str:
        return "CleanupStats(" + ", ".join(f"{k}={v}" for k, v in vars(self).items()) + ")"


class CleanupCandidateFile:
    def __init__(self, path, kind, unverified, size_bytes):
        self.path, self.kind, self.unverified, self.size_bytes = str(path), str(kind), bool(unverified), int(size_bytes)

    def __repr__(self) -> str:
        return f"CleanupCandidateFile(path={self.path!r}, kind={self.kind!r}, size_bytes={self.size_bytes})"


class CleanupExplanation:
    """Mirrors ``lance.dataset.CleanupExplanation``."""

    def __init__(self, read_version, stats, candidate_files, candidate_files_truncated, candidate_file_limit):
        self.read_version = read_version
        self.stats = stats
        self.candidate_files = candidate_files
        self.candidate_files_truncated = candidate_files_truncated
        self.candidate_file_limit = candidate_file_limit
        self.referenced_branches = []
        self.warnings = []


@dataclasses.dataclass
class ColumnOrdering:
    """Mirrors ``lance.dataset.ColumnOrdering``: one sort key of ``order_by``."""

    column_name: str
    ascending: bool = True
    nulls_first: bool = False


def _total_order_key(column):
    """Floats as integers that sort in IEEE total order (Rust's total_cmp, which the sort in Lance
    uses: -NaN < -inf < ... < -0.0 < 0.0 < ... < inf < NaN), nulls kept; other columns unchanged.
    Arrow's own sort ranks NaN with the nulls and -0.0 equal to 0.0."""
    if isinstance(column, pa.ChunkedArray):
        column = column.combine_chunks()
    widths = {pa.float64(): (np.int64, 63), pa.float32(): (np.int32, 31), pa.float16(): (np.int16, 15)}
    if column.type not in widths:
        return column
    int_type, sign = widths[column.type]
    bits = np.frombuffer(column.buffers()[1], dtype=int_type, count=len(column) + column.offset)[column.offset:]
    unsigned = np.dtype(int_type).str.replace("i", "u")
    flip = ((bits >> sign).view(unsigned) >> 1).view(int_type)
    keys = bits ^ flip
    return pa.array(keys, mask=column.is_null().to_numpy(zero_copy_only=False) if column.null_count else None)


def _orderings(ds: "LanceDataset", order_by) -> List[ColumnOrdering]:
    """``order_by`` (column names or ColumnOrdering): each a top-level column, named exactly (Lance
    resolves sort columns by exact name)."""
    if not order_by:
        return []
    if isinstance(order_by, (str, ColumnOrdering)):
        order_by = [order_by]
    out = []
    for o in order_by:
        if isinstance(o, str):
            o = ColumnOrdering(o)
        elif not isinstance(o, ColumnOrdering) and hasattr(o, "column_name"):
            o = ColumnOrdering(o.column_name, bool(getattr(o, "ascending", True)), bool(getattr(o, "nulls_first", False)))
        elif not isinstance(o, ColumnOrdering):
            raise TypeError(f"order_by takes column names or ColumnOrdering, got {type(o).__name__}")
        if o.column_name not in ds._data_schema.names:
            if "." in o.column_name and _resolve_path(ds._data_schema, o.column_name) is not None:
                raise unsupported("order_by on a nested field")
            raise ValueError(f"Invalid user input: Column {o.column_name} not found")
        out.append(ColumnOrdering(o.column_name, bool(o.ascending), bool(o.nulls_first)))
    return out


def _blob_mode(blob_handling) -> int:
    """pylance's blob_handling names, as nanolance's reader modes. The default, as in pylance: a blob
    column comes back as its description."""
    if blob_handling is None:
        return _nanolance.BLOB_DESCRIPTIONS
    name = str(getattr(blob_handling, "value", blob_handling)).lower()
    if name in ("all_binary", "allbinary"):
        return _nanolance.BLOB_BINARY
    if name in ("blobs_descriptions", "all_descriptions", "blobsdescriptions", "alldescriptions"):
        return _nanolance.BLOB_DESCRIPTIONS
    raise ValueError(f"unknown blob_handling {blob_handling!r}")


def _version_summary(info: dict) -> Dict[str, str]:
    frags = info["fragments"]
    files = sum(len(f["files"]) for f in frags)
    deletions = sum(1 for f in frags if f["deletion_file"])
    return {
        "total_data_file_rows": str(sum(int(f["physical_rows"]) * len(f["files"]) for f in frags)),
        "total_data_files": str(files),
        "total_deletion_file_rows": str(sum(int(f["deleted_rows"]) for f in frags)),
        "total_deletion_files": str(deletions),
        "total_files_size": str(sum(int(fi["size_bytes"]) for f in frags for fi in f["files"])),
        "total_fragments": str(len(frags)),
        "total_rows": str(sum(int(f["physical_rows"]) - int(f["deleted_rows"]) for f in frags)),
    }


def _index_list(indices) -> List[int]:
    if isinstance(indices, (pa.Array, pa.ChunkedArray)):
        indices = indices.to_pylist()
    else:
        try:
            import numpy as np

            if isinstance(indices, np.ndarray):
                indices = indices.tolist()
        except ImportError:  # pragma: no cover
            pass
    return [int(i) for i in indices]


_VERSION_COLUMNS = ("_row_created_at_version", "_row_last_updated_at_version")
_SYSTEM_COLUMNS = ("_rowid", "_rowaddr", "_rowoffset", "_distance") + _VERSION_COLUMNS
_ROW_ID_REFERENCE = None


def _references_row_ids(sql: Optional[str]) -> bool:
    """Whether a filter reads `_rowid` or `_rowaddr` (which the scan cannot push down)."""
    global _ROW_ID_REFERENCE
    if sql is None:
        return False
    if _ROW_ID_REFERENCE is None:
        import re

        _ROW_ID_REFERENCE = re.compile(r"(?<![A-Za-z0-9_])_row(id|addr)(?![A-Za-z0-9_])")
    return _ROW_ID_REFERENCE.search(sql) is not None


def _parse_index_uuid(index_uuid) -> Optional[bytes]:
    """A segment UUID's 16 bytes; None for none. A malformed one is a ValueError, as pylance's."""
    import uuid as uuid_module

    if index_uuid is None:
        return None
    try:
        return uuid_module.UUID(str(index_uuid)).bytes
    except ValueError as exc:
        raise ValueError(f"Invalid UUID string for index_uuid: {exc}") from None


def _float32_matrix(values, dim: int) -> np.ndarray:
    """A model (FixedSizeListArray, fixed-shape tensor, or 2-D array) as float32 rows of `dim`."""
    if isinstance(values, pa.ChunkedArray):
        values = values.combine_chunks()
    if isinstance(values, pa.ExtensionArray):
        values = values.storage
    if isinstance(values, pa.FixedSizeListArray):
        if values.type.list_size != dim:
            raise ValueError(f"the model's vectors have dimension {values.type.list_size}, the column {dim}")
        values = values.flatten().to_numpy(zero_copy_only=False)
    matrix = np.ascontiguousarray(np.asarray(values), dtype=np.float32)
    if matrix.size % dim != 0 or (matrix.ndim == 2 and matrix.shape[1] != dim):
        raise ValueError(f"the model's vectors do not have the column's dimension {dim}")
    return matrix.reshape(-1, dim)


def _index_of(message: bytes) -> Index:
    """An IndexMetadata message as pylance's ``Index``."""
    import uuid as uuid_module
    from datetime import timezone

    from nanolance.lance.bitmap import Bitmap

    d = _nanolance._index_segment_decode(message)
    created = datetime.fromtimestamp(d["created_at"] / 1000, tz=timezone.utc) if d["created_at"] else None
    return Index(uuid=str(uuid_module.UUID(bytes=d["uuid"])), name=d["name"], fields=list(d["fields"]),
                 dataset_version=d["dataset_version"], fragment_ids=Bitmap(d["fragment_ids"] or []),
                 index_version=d["index_version"], created_at=created, base_id=None,
                 files=[IndexFile(path, size) for path, size in d["files"]],
                 index_details=(d["details_type_url"], d["details_value"]) if d["details_type_url"] else None,
                 covering_fields=[])


def _segment_message(ds: "LanceDataset", segment) -> bytes:
    """An ``Index`` (or ``IndexSegment``) as an IndexMetadata message. Without index details they are
    inferred from the segment's files, as Lance infers them."""
    import uuid as uuid_module

    message = getattr(segment, "_nl_message", b"")
    if message:
        return message
    if not all(hasattr(segment, a) for a in ("uuid", "name", "fields", "dataset_version", "fragment_ids")):
        raise TypeError(f"expected an Index from create_index_uncommitted, got {type(segment).__name__}")
    uuid_bytes = uuid_module.UUID(str(segment.uuid)).bytes
    details = getattr(segment, "index_details", None)
    if details is None:
        with native():
            names = {f["id"]: f for f in _nanolance._ds_fields(ds._uri, ds._version)}
        field = names.get(segment.fields[0]) if segment.fields else None
        column = ""
        while field is not None:
            column = field["name"] + ("." + column if column else "")
            field = names.get(field["parent_id"])
        with native():
            details = _nanolance._index_segment_details(ds._uri, column, uuid_bytes)
    created = getattr(segment, "created_at", None)
    return _nanolance._index_segment_encode({
        "uuid": uuid_bytes, "name": str(segment.name), "fields": [int(f) for f in segment.fields],
        "covering_fields": [int(f) for f in (getattr(segment, "covering_fields", None) or [])],
        "dataset_version": int(segment.dataset_version),
        "fragment_ids": None if segment.fragment_ids is None else sorted(int(f) for f in segment.fragment_ids),
        "index_version": int(getattr(segment, "index_version", 0)),
        "created_at": int(created.timestamp() * 1000) if created is not None else 0,
        "details_type_url": str(details[0]), "details_value": bytes(details[1]),
        "files": [(f.path, int(f.size_bytes)) for f in (getattr(segment, "files", None) or [])],
    })


def _granularity_name(value) -> str:
    """A document granularity argument ("row" or "list_element", or the enum) as its name."""
    from nanolance.lance.query import DocumentGranularity

    return DocumentGranularity(value).value


@contextlib.contextmanager
def _lance_errors():
    """Errors raised as pylance raises them: its Rust core's (k-means, PQ training, a name taken)
    as RuntimeError, its Python checks' as ValueError."""
    try:
        yield
    except RuntimeError as exc:
        text = str(exc)
        if text.startswith("dimension (") or "num_sub_vectors are required" in text:
            raise ValueError(text) from None
        if "mismatch across shards" in text or "do not share a storage format" in text or (
                "multivector type supports only cosine distance" in text):  # pylance's Rust error, as it raises it
            raise RuntimeError(f"LanceError(Index): {text}") from None
        if text.startswith(("KMeans cannot train", "Not enough rows to train PQ")):
            raise RuntimeError(f"Unprocessable: {text}") from None  # Lance's Error::unprocessable, as pylance words it
        if ("KMeans cannot train" in text or "Not enough rows to train PQ" in text or "already exists" in text
                or "num_bits" in text):
            raise RuntimeError(text) from None
        if text.startswith("FTS field path ") and "does not exist in the dataset schema" in text:
            raise RuntimeError(f"LanceError(Index): {text}") from None
        from nanolance.lance._errors import translate
        raise translate(text) from None


def _coerce_query_vector(query):
    """A query vector as a float array and its length, coerced as pylance's ``_coerce_query_vector``
    (Apache-2.0, the Lance authors) coerces it; several vectors become a list array."""
    if hasattr(query, "__getitem__") and not isinstance(query, (str, bytes)) and len(query) > 0 and isinstance(
            query[0], (list, tuple, np.ndarray, pa.Array)):
        dim = len(query[0])
        vectors = []
        for q in query:
            if len(q) != dim:
                raise ValueError(f"All query vectors must have the same length, but got {dim} and {len(q)}")
            vectors.append(_coerce_query_vector(q)[0])
        return pa.array(vectors, type=pa.list_(pa.float32())), dim
    if isinstance(query, pa.Scalar):
        if isinstance(query, pa.ExtensionScalar):
            query = query.value
        if isinstance(query.type, pa.FixedSizeListType):
            query = query.values
    elif isinstance(query, (list, tuple, np.ndarray)):
        query = pa.FloatingPointArray.from_pandas(np.array(query).astype("float64"), type=pa.float32())
    elif not isinstance(query, pa.Array):
        try:
            query = pa.array(query)
        except Exception:
            raise TypeError("Query vectors should be an array of floats, "
                            f"got {type(query)} which we cannot coerce to a float array") from None
    if not isinstance(query, pa.FloatingPointArray):
        if pa.types.is_integer(query.type):
            query = query.cast(pa.float32())
        else:
            raise TypeError(f"query vector must be list-like or pa.FloatingPointArray but received {query.type}")
    return query, len(query)


def _query_rows(q) -> tuple:
    """The query vectors of ``q`` as float32 rows, and whether ``q`` is a batch (a 2-D array or a list of
    vectors). Each row of a batch runs as a single query; the results carry ``query_index``."""
    array, _ = _coerce_query_vector(q)
    if pa.types.is_list(array.type):
        return [np.asarray(v, np.float32) for v in array.to_pylist()], True
    return [np.asarray(array.to_numpy(zero_copy_only=False), np.float32).ravel()], False


def _fts_query_json(query) -> str:
    """``full_text_query=`` (a string, ``{"query": ..., "columns": [...]}``, or a lance.query object) as
    the query JSON nanolance's search reads."""
    import json

    if isinstance(query, str):
        if len(query) >= 2 and query[0] == '"' and query[-1] == '"':
            # pylance: a string in double quotes is an exact phrase on the indexed column.
            return json.dumps({"match_phrase": {"column": None, "terms": query[1:-1], "slop": 0}})
        return json.dumps(query)
    if isinstance(query, dict):
        if "query" in query:
            columns = query.get("columns")
            if isinstance(columns, str):
                columns = [columns]
            return json.dumps({"query": query["query"], "columns": columns})
        return json.dumps(query)
    inner = getattr(query, "inner", None)
    spec = getattr(inner, "spec", None)
    if spec is None:
        raise TypeError(f"full_text_query must be a string, a dict or a lance.query query, got {type(query)}")
    return json.dumps(spec)


def _nearest_query(ds, nearest, limit=None) -> dict:
    """``nearest={...}`` checked as pylance checks it. Without ``k``, the scan's ``limit`` is k."""
    if not isinstance(nearest, dict):
        raise TypeError(f"nearest must be a dict, got {type(nearest)}")
    known = {"column", "q", "k", "metric", "distance_type", "nprobes", "minimum_nprobes", "maximum_nprobes",
             "refine_factor", "use_index", "ef", "query_parallelism", "approx_mode", "distance_range"}
    unknown = set(nearest) - known
    if unknown:
        raise TypeError(f"nearest() got unexpected keyword arguments {sorted(unknown)}")
    column = nearest.get("column")
    rows, batch = _query_rows(nearest.get("q"))
    multi = False
    node = None
    for i, part in enumerate(str(column).split(".")):
        if i > 0 and not pa.types.is_struct(node.type):
            node = None
            break
        node = {f.name.lower(): f for f in (ds._data_schema if i == 0 else node.type)}.get(part.lower())
        if node is None:
            break
    if node is None:
        raise ValueError(f"Embedding column {column} is not in the dataset")
    arrow_type = node.type
    storage = getattr(arrow_type, "storage_type", arrow_type)
    if pa.types.is_fixed_size_list(storage):
        dim = storage.list_size
    elif pa.types.is_list(storage) and pa.types.is_fixed_size_list(storage.value_type):
        # A multivector column: a list of vectors is one query (its vectors are summed, as Lance does).
        multi = True
        dim = storage.value_type.list_size
        if batch and pa.types.is_uint8(storage.value_type.value_type) and _nanolance.get_compat() != "lance15":
            # pylance 12 turns a list of vectors into a float32 query, which a uint8 column refuses
            # (pylance 15 casts it to the column's bytes and searches by Hamming distance)
            raise ValueError(f"Invalid user input: Column {column} has element type UInt8 and the query vector "
                             "is Float32")
    else:
        raise TypeError(f"Query column {column} must be a vector. Got {arrow_type}.")
    if not multi and batch and "query_index" in ds._data_schema.names:
        raise ValueError("Invalid user input: batch nearest neighbor search cannot be used on datasets "
                         "with column 'query_index'")
    if len(rows[0]) != dim:
        # pylance's message: for a batch, the size it names is the number of query rows.
        size = len(rows) if batch else len(rows[0])
        raise ValueError(f"Query vector size {size} does not match index column size {dim}")
    k, nprobes = nearest.get("k"), nearest.get("nprobes")
    if k is None and limit is not None:
        k = limit
    query_parallelism = nearest.get("query_parallelism")
    if query_parallelism is not None and int(query_parallelism) < -1:
        raise ValueError(f"query_parallelism must be >= -1 but got {query_parallelism}")
    approx_mode = nearest.get("approx_mode")
    if approx_mode is not None and approx_mode not in ("fast", "normal", "accurate"):
        raise ValueError(f"approx_mode must be one of 'fast', 'normal', or 'accurate', got '{approx_mode}'")
    minimum, maximum = nearest.get("minimum_nprobes"), nearest.get("maximum_nprobes")
    refine = nearest.get("refine_factor")
    if k is not None and int(k) <= 0:
        raise ValueError(f"Nearest-K must be > 0 but got {k}")
    if nprobes is not None and int(nprobes) <= 0:
        raise ValueError(f"Nprobes must be > 0 but got {nprobes}")
    if minimum is not None and int(minimum) < 0:
        raise ValueError(f"Minimum nprobes must be >= 0 but got {minimum}")
    if maximum is not None and int(maximum) < 0:
        raise ValueError(f"Maximum nprobes must be >= 0 but got {maximum}")
    if nprobes is not None:
        if minimum is not None or maximum is not None:
            raise ValueError("nprobes cannot be set in combination with minimum_nprobes or maximum_nprobes")
        minimum = maximum = nprobes
    if minimum is not None and maximum is not None and int(minimum) > int(maximum):
        raise ValueError("minimum_nprobes must be <= maximum_nprobes")
    if refine is not None and int(refine) < 1:
        raise ValueError(f"Refine factor must be 1 or more got {refine}")
    ef = nearest.get("ef")
    if ef is not None and int(ef) <= 0:
        raise ValueError(f"ef must be > 0 but got {ef}")
    lower = upper = None
    distance_range = nearest.get("distance_range")
    if distance_range is not None:
        if len(distance_range) != 2:
            raise ValueError("distance_range must be a tuple of (lower_bound, upper_bound)")
        lower, upper = distance_range
    metric = nearest.get("metric") or nearest.get("distance_type")
    shared = {
        "column": str(column), "k": 10 if k is None else int(k),
        "minimum_nprobes": 1 if minimum is None else int(minimum),
        "maximum_nprobes": None if maximum is None else int(maximum),
        "refine_factor": None if refine is None else int(refine),
        "metric": None if metric is None else str(metric),
        "use_index": nearest.get("use_index", True) is not False,
        "lower_bound": None if lower is None else float(lower),
        "upper_bound": None if upper is None else float(upper),
        "ef": None if ef is None else int(ef),
        # IVF_RQ only (the other kinds ignore it, as pylance does); 'normal' is the default.
        "approx_mode": approx_mode,
    }
    elem = storage.value_type.value_type if multi else getattr(storage, "value_type", None)
    if elem is not None and pa.types.is_float16(elem):
        # pylance casts the query to the column's element type: a float16 column's query is rounded
        # (measured: its exact distances equal ours to 1e-7 only with the rounded query)
        rows = [row.astype(np.float16).astype(np.float32) for row in rows]
    if multi:
        # The query's vectors one after another (the scanner reads them as n x dim).
        return dict(shared, q=[x for row in rows for x in row.tolist()], vectors=len(rows))
    if batch:
        # One query per row, in row order: the list is the batch (see ScannerBuilder._nearest_table).
        return [dict(shared, q=row.tolist(), vectors=1) for row in rows]
    return dict(shared, q=rows[0].tolist(), vectors=1)


def _search_filter_parts(filter):
    """(the filter, a full-text query filter): `filter=MatchQuery(...)` is a query filter alone; a dict
    is `{"expr_filter": ..., "search_filter": ...}`."""
    from nanolance.lance.query import FullTextQuery

    if isinstance(filter, dict) and ("search_filter" in filter or "expr_filter" in filter):
        return filter.get("expr_filter"), filter.get("search_filter")
    if isinstance(filter, FullTextQuery):
        return None, filter
    return filter, None


def _filter_sql(filter) -> Optional[str]:
    """A filter as SQL: a string as given, a pyarrow compute expression translated."""
    if filter is None:
        return None
    if isinstance(filter, str):
        return filter if filter.strip() else None
    try:
        import pyarrow.compute as pc

        if isinstance(filter, pc.Expression):
            return _expression_sql(filter)
    except ImportError:  # pragma: no cover
        pass
    raise unsupported(f"filters of type {type(filter).__name__} (use SQL or a pyarrow.compute.Expression)")


def _expression_sql(expr) -> str:
    """pyarrow.compute.Expression -> SQL, from its string form: (a > 1), ((a == "x") and is_null(b)),
    is_in(a, {value_set=int64:[1, 2], ...}), invert(...)."""
    import re

    text = str(expr)

    def value_set(m):
        body = m.group(2)
        items = body.split(":", 1)[1] if ":" in body.split("[", 1)[0] else body
        items = items.strip().lstrip("[").rstrip("]")
        return f"({m.group(1)} IN ({items}))"

    text = re.sub(r'is_in\(([^,]+), \{value_set=([^}]*?\])[^}]*\}\)', value_set, text)
    text = re.sub(r", \{[^}]*\}\)", ")", text)  # function options: is_null(a, {nan_is_null=false})

    # pyarrow prints temporal scalars bare: a timestamp as "2021-01-01 02:00:00.000[Z]" (a zoned one
    # in UTC, how the column holds it too), a date as "2021-01-01". Outside string literals, they
    # become SQL's TIMESTAMP and DATE literals.
    def temporal(segment):
        segment = re.sub(r"(?<![\w'])(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}(?:\.\d+)?)Z?(?![\w'])",
                         lambda m: f"TIMESTAMP '{m.group(1)}'", segment)
        return re.sub(r"(?<![\w'-])(\d{4}-\d{2}-\d{2})(?![\w:'-]| \d)", lambda m: f"DATE '{m.group(1)}'", segment)

    parts = re.split(r'("(?:[^"\\]|\\.)*")', text)
    text = "".join(part if i % 2 else temporal(part) for i, part in enumerate(parts))
    # pyarrow quotes strings with double quotes; SQL uses single.
    text = re.sub(r'"((?:[^"\\]|\\.)*)"', lambda m: "'" + m.group(1).replace("'", "''") + "'", text)
    return _drop_null_guards(text)


def _split_call(text: str, start: int):
    """The arguments of the call whose "(" is at ``start`` (top-level commas, quotes respected) and the
    index just past its ")"; None when unbalanced."""
    depth, quote, args, begin = 0, False, [], start + 1
    for i in range(start, len(text)):
        c = text[i]
        if c == "'":
            quote = not quote
        elif quote:
            continue
        elif c == "(":
            depth += 1
        elif c == ")":
            depth -= 1
            if depth == 0:
                args.append(text[begin:i].strip())
                return args, i + 1
        elif c == "," and depth == 1:
            args.append(text[begin:i].strip())
            begin = i + 1
    return None


def _drop_null_guards(text: str) -> str:
    """DuckDB (2.0) pushes ``s IN (...)`` down as ``if_else(is_valid(s), (s IN (...)), null[bool])``. That
    is exactly ``s IN (...)`` (NULL when s is NULL either way), so it becomes that. Any other if_else
    is left as is, for the parser to refuse."""
    import re

    out, pos = [], 0
    for m in re.finditer(r"\bif_else\(", text):
        if m.start() < pos:
            continue
        split = _split_call(text, m.end() - 1)
        if split is None:
            break
        args, end = split
        guard = re.fullmatch(r"is_valid\((\w+)\)", args[0]) if len(args) == 3 else None
        if guard and re.fullmatch(r"null\[\w+\]", args[2]) and \
                re.fullmatch(r"\(\s*" + re.escape(guard.group(1)) + r" IN \(.*\)\s*\)", args[1], re.S):
            out.append(text[pos:m.start()])
            out.append(args[1])
            pos = end
    out.append(text[pos:])
    return "".join(out)


# The column a partial-schema merge's filled source carries: the address of the dataset row each row replaces.
_ROW_ADDRESS_COLUMN = "__nanolance_row_address"


def _rows_with_source_keys(target: pa.Table, source: pa.Table, n_keys: int) -> pa.Table:
    """The rows of ``target`` whose key columns (k0, k1, ...) each hold a value the source has in that column: a
    superset of the rows the join can match, so a merge of a few rows into a large dataset joins a few rows.
    A key type ``is_in`` cannot compare (a list, a struct) keeps every row."""
    import pyarrow.compute as pc

    mask = None
    for i in range(n_keys):
        try:
            column = pc.is_in(target.column(f"k{i}"), value_set=source.column(f"k{i}").combine_chunks())
        except (pa.ArrowNotImplementedError, pa.ArrowInvalid, pa.ArrowTypeError):
            continue
        mask = column if mask is None else pc.and_(mask, column)
    return target if mask is None else target.filter(mask)


class MergeInsertBuilder:
    """Mirrors ``lance.dataset.MergeInsertBuilder``."""

    def __init__(self, dataset: LanceDataset, on):
        if on is None:
            # The schema's (unenforced) primary key, as Lance does it: the columns that are keys, by position
            # (a field with no position is ordered by its place in the schema).
            from nanolance.lance.schema import primary_key_of_metadata
            keyed = []
            for index, f in enumerate(dataset._data_schema):
                meta = {k.decode("utf-8", "replace"): v.decode("utf-8", "replace") for k, v in (f.metadata or {}).items()}
                is_key, position = primary_key_of_metadata(meta)
                if is_key:
                    keyed.append(((0, position, index) if position else (1, 0, index), f.name))
            on = [name for _, name in sorted(keyed)]
            if not on:
                raise ValueError(
                    "Invalid user input: A merge insert operation requires join keys: specify `on` columns "
                    "explicitly or configure a primary key in the dataset schema"
                )
        self._ds = dataset
        self._on = [on] if isinstance(on, str) else list(on)
        self._update_all = False
        self._insert_all = False
        self._delete_by_source = False
        self._delete_condition = ""
        self._update_condition = ""
        self._when_matched = ""  # "fail" / "delete"; otherwise by _update_all
        self._write_mode = "auto"
        self._target_bases = None
        self._target_all_bases = False
        self._include_primary = True
        self._allow_outside = False
        self._retries = 10  # conflict_retries
        self._retry_timeout = 30.0  # retry_timeout, seconds
        self._timeout: Optional[float] = None  # a hard limit on the whole merge (LanceDB's execute timeout)
        self._use_index = True
        self._attempts = 0  # how many times the last execute made the merge

    def allow_external_blob_outside_bases(self, allow: bool = True) -> "MergeInsertBuilder":
        """Accept external blob URIs outside the dataset's registered bases, stored as absolute URIs, as
        ``write_dataset(..., allow_external_blob_outside_bases=True)`` does. nanolance-only: pylance 12.0.0's
        merge_insert has no such switch and refuses them. The dataset it writes reads in pylance as one
        written by write_dataset with the flag."""
        self._allow_outside = bool(allow)
        return self

    def when_matched_update_all(self, condition: Optional[str] = None) -> "MergeInsertBuilder":
        """Update matched rows; with `condition` (SQL over `source.<col>` and `target.<col>`), only
        those for which it is TRUE."""
        self._update_all = True
        self._update_condition = condition or ""
        self._when_matched = ""
        return self

    def when_matched_fail(self) -> "MergeInsertBuilder":
        """Fail the whole merge if a source row matches a row of the dataset."""
        self._when_matched = "fail"
        self._update_all = False
        return self

    def when_matched_delete(self) -> "MergeInsertBuilder":
        """Delete the dataset's rows the source matches (the source needs only the keys)."""
        self._when_matched = "delete"
        self._update_all = False
        return self

    def write_mode(self, mode: str) -> "MergeInsertBuilder":
        """How the merged rows are written: 'auto' and 'rewrite_rows' write whole rows to new fragments;
        'rewrite_columns' patches the source's columns into the fragments that hold the matched rows
        (an update_all merge without a condition; one with a condition is written as whole rows)."""
        if mode not in ("auto", "rewrite_rows", "rewrite_columns"):
            raise ValueError(f"Invalid write_mode: {mode}. Expected one of 'auto', 'rewrite_rows', 'rewrite_columns'")
        self._write_mode = mode
        return self

    def target_bases(self, bases) -> "MergeInsertBuilder":
        """The new data files go to these bases, in turn: by name or path (the dataset's own uri is its
        primary storage)."""
        self._target_bases = list(bases)
        return self

    def target_all_bases(self, include_primary: bool = True) -> "MergeInsertBuilder":
        """The new data files go to every base in turn, the dataset's own storage first unless
        ``include_primary`` is false."""
        self._target_all_bases = True
        self._include_primary = bool(include_primary)
        return self

    def when_not_matched_insert_all(self) -> "MergeInsertBuilder":
        self._insert_all = True
        return self

    def when_not_matched_by_source_delete(self, expr: Optional[str] = None) -> "MergeInsertBuilder":
        self._delete_by_source = True
        self._delete_condition = "" if expr is None else _filter_sql(expr) or ""
        return self

    def conflict_retries(self, max_retries: int) -> "MergeInsertBuilder":
        """How many times a merge that loses a commit race to another writer is made again, from the latest
        version (default 10; 0: fail on the first conflict with "Too many concurrent writers")."""
        retries = int(max_retries)
        if not 0 <= retries < 2 ** 32:
            raise OverflowError("out of range integral type conversion attempted")
        self._retries = retries
        return self

    def retry_timeout(self, timeout) -> "MergeInsertBuilder":
        """How long after the first attempt began a re-run may still start (default 30 s). The first attempt
        always runs to the end."""
        seconds = timeout.total_seconds() if isinstance(timeout, timedelta) else float(timeout)
        if seconds < 0:
            raise ValueError("retry_timeout must not be negative")
        self._retry_timeout = seconds
        return self

    def use_index(self, use_index: bool) -> "MergeInsertBuilder":
        """Recorded, and shown by ``explain_plan(verbose=True)``. nanolance matches keys with a hash join over
        the dataset's key columns and never reads an index for it, so the merge is the full scan that
        ``use_index(False)`` asks for either way; the result is the same as Lance's with or without one."""
        self._use_index = bool(use_index)
        return self

    def _clauses(self) -> str:
        matched = ("UpdateAll" if self._update_all else "Fail" if self._when_matched == "fail"
                   else "Delete" if self._when_matched == "delete" else "Keep")
        not_matched = "InsertAll" if self._insert_all else "Keep"
        by_source = "Delete" if self._delete_by_source else "Keep"
        return (f"MergeInsert: on=[{', '.join(self._on)}], when_matched={matched}, "
                f"when_not_matched={not_matched}, when_not_matched_by_source={by_source}")

    def explain_plan(self, source_schema: Optional[pa.Schema] = None, verbose: bool = False) -> str:
        """The merge's clauses. nanolance runs a merge as one key join (no operator tree), so the plan is
        the clauses; ``verbose`` adds the conditions and the write mode."""
        lines = [self._clauses()]
        if verbose:
            if self._update_condition:
                lines.append(f"  when_matched_update_condition={self._update_condition}")
            if self._delete_condition:
                lines.append(f"  when_not_matched_by_source_delete_condition={self._delete_condition}")
            lines.append(f"  write_mode={self._write_mode}")
            lines.append(f"  key_match=hash join over a scan of the key columns (use_index={self._use_index}: "
                         "nanolance reads no index for a merge)")
        return "\n".join(lines)

    def analyze_plan(self, source, *, schema: Optional[pa.Schema] = None) -> str:
        """The plan with the metrics of the merge, which runs: its new and rewritten data files are written
        as the merge writes them, but nothing is committed. The dataset's version is unchanged and the
        files are left unreferenced, as Lance leaves them."""
        txn, stats = self.execute_uncommitted(source, schema=schema)
        before = {f._path for frag in self._ds.get_fragments() for f in frag.files}
        written = [f for frag in [*txn.operation.new_fragments, *txn.operation.updated_fragments]
                   for f in frag.files if f._path not in before]
        metrics = {
            "bytes_written": sum(f.file_size_bytes or 0 for f in written),
            "num_deleted_rows": stats["num_deleted_rows"],
            "num_files_written": len(written),
            "num_inserted_rows": stats["num_inserted_rows"],
            "num_updated_rows": stats["num_updated_rows"],
        }
        return f"{self._clauses()}, metrics=[{', '.join(f'{k}={v}' for k, v in metrics.items())}]"

    def execute(self, data_obj, *, schema: Optional[pa.Schema] = None) -> Dict[str, int]:
        self._deadline = None if self._timeout is None else time.monotonic() + self._timeout
        self._attempts = 0
        reader = _coerce_reader(data_obj, schema)
        if _nanolance.get_compat() == "lance15":
            reader = _promote_legacy_blobs(reader)  # a legacy blob source matches a Blob v2 column
        target = self._ds._data_schema
        if not (self._update_all or self._insert_all or self._delete_by_source or self._when_matched):
            raise ValueError("Invalid user input: The merge insert job is not configured to change the data in any way")
        if self._when_matched == "delete" and not self._insert_all:
            # Only the keys matter: the source may hold just those.
            unexpected = [n for n in reader.schema.names if n not in target.names]
            if unexpected:
                _check_append_schema(target, reader.schema, allow_subset=True)
            keys = reader.read_all().select(self._on)
            with native():
                stats, _, self._transaction = _nanolance._ds_merge_insert(
                    self._ds.uri, self._on, False, False, self._delete_by_source, self._delete_condition,
                    self._fill_missing_columns(pa.RecordBatchReader.from_batches(keys.schema, keys.to_batches()),
                                               target, read_old=False),
                    "", "delete", self._uncommitted, *self._targets(), self._ds._version, True, "", self._retries,
                    self._retry_timeout, self._remaining())
            self._ds._refresh_latest("Update")
            self._attempts = int(stats.pop("num_attempts", 1))
            return {k: int(v) for k, v in stats.items()}
        _check_append_schema(target, reader.schema, allow_subset=True)
        _warn_mixed_format(self._ds._info, self._ds._uri)
        dirs, base_ids = self._targets()
        if self._write_mode == "rewrite_columns":
            if len(reader.schema.names) >= len(target.names) or self._insert_all:
                raise OSError(
                    "Invalid user input: MergeInsertWriteMode::RewriteColumns cannot express this merge insert: "
                    + ("the source covers every dataset column, so there is nothing to skip; "
                       if len(reader.schema.names) >= len(target.names) else "")
                    + ("inserting unmatched source rows adds rows, which patching cannot do. " if self._insert_all
                       else "")
                    + "Use MergeInsertWriteMode::Auto or RewriteRows instead."
                )
            if self._update_all and not self._delete_by_source and not self._update_condition:
                return self._rewrite_columns(reader.read_all())
        if len(reader.schema.names) < len(target.names):
            return self._merge_partial(reader.read_all(), target, dirs, base_ids)
        return self._merge_whole(reader, target, set(reader.schema.names), dirs, base_ids, self._ds._version, True)

    def _merge_partial(self, source: pa.Table, target: pa.Schema, dirs, base_ids) -> Dict[str, int]:
        """A merge of part of the dataset's columns. A matched row keeps its values in the columns the source
        lacks, read from the version the merge is made from. After a commit conflict the merge is made again
        from the latest version, re-read and re-filled: replaying the values read before would write them back
        over the concurrent change (Lance re-runs the sparse source the same way)."""
        given = set(source.column_names)
        ds = self._ds
        start = time.monotonic()
        for tries in itertools.count(1):
            reader = pa.RecordBatchReader.from_batches(source.schema, source.to_batches())
            filled = self._fill_missing_columns(reader, target, dataset=ds)
            try:
                out = self._merge_whole(filled, target, given, dirs, base_ids, ds._version, False,
                                        address_column=_ROW_ADDRESS_COLUMN)
                self._attempts = tries
                return out
            except (OSError, ValueError) as e:
                if not str(e).lower().startswith("commit conflict") or self._uncommitted:
                    raise
                if tries > self._retries:
                    raise OSError(f"Too many concurrent writers. Attempted {self._retries} retries. ({e})") from None
                if time.monotonic() - start >= self._retry_timeout:
                    raise OSError(f"Too many concurrent writers. Attempted {tries} times, but failed on "
                                  f"retry_timeout of {self._retry_timeout:.3f} seconds. ({e})") from None
            ds = ds.checkout_version(ds.latest_version)
        raise AssertionError("unreachable")

    def _merge_whole(self, reader: pa.RecordBatchReader, target: pa.Schema, given, dirs, base_ids,
                     read_version: int, rerun_on_conflict: bool, address_column: str = "") -> Dict[str, int]:
        """The native merge of a source with every column of the dataset (``given``: the ones the caller
        supplied), made from ``read_version``. ``address_column``: the source also has that column, the address of
        the dataset row each source row replaces (MergeInsertSpec::address_column)."""
        # The source's external blob URIs, refused as Lance refuses them. A blob column the source leaves out
        # keeps the dataset's own blobs, whose links were accepted when they were written: not checked again.
        blob_columns = [i for i, f in enumerate(target) if _is_blob_v2(f) and f.name in given]

        def checked(batch):
            return _blob_batch(batch, blob_columns, "reference", self._allow_outside) if blob_columns else batch

        schema = target.append(pa.field(address_column, pa.uint64())) if address_column else target

        def whole(batch):
            out = _conform(batch, target)
            if address_column:
                out = pa.RecordBatch.from_arrays([*out.columns, batch.column(address_column)], schema=schema)
            return checked(out)

        if blob_columns:  # refused before the merge starts, not from inside its stream
            conformed = pa.RecordBatchReader.from_batches(schema, iter([whole(b) for b in reader]))
        else:
            conformed = pa.RecordBatchReader.from_batches(schema, (whole(b) for b in reader))
        with native():
            stats, _, self._transaction = _nanolance._ds_merge_insert(
                self._ds.uri, self._on, self._update_all, self._insert_all, self._delete_by_source,
                self._delete_condition, conformed, self._update_condition, self._when_matched, self._uncommitted,
                dirs, base_ids, read_version, rerun_on_conflict, address_column, self._retries,
                self._retry_timeout, self._remaining())
        self._ds._refresh_latest("Update")
        self._attempts = int(stats.pop("num_attempts", 1))
        return {k: int(v) for k, v in stats.items()}

    def _remaining(self) -> Optional[float]:
        """Seconds left of the hard time limit (``_deadline``), None without one."""
        deadline = getattr(self, "_deadline", None)
        return None if deadline is None else max(0.0, deadline - time.monotonic())

    _uncommitted = False
    _transaction = None
    _columns_transaction = None

    def _rewrite_columns(self, source: pa.Table) -> Dict[str, int]:
        """write_mode("rewrite_columns"): the source's columns patched into the fragments holding the
        matched rows (LanceFragment.update_columns, joined on each row's address), committed as one
        Update with update_mode rewrite_columns. No fragment is added or renumbered, and the columns
        the source lacks are neither read nor written."""
        for k in self._on:
            if k not in source.column_names:
                raise ValueError(f"the source has no key column '{k}'")
        names = [f"k{i}" for i in range(len(self._on))]
        keys = self._ds.to_table(columns=self._on, with_row_address=True)
        left = pa.table({**{n: source.column(k) for n, k in zip(names, self._on)},
                         "__source": pa.array(np.arange(source.num_rows, dtype=np.int64))})
        right = pa.table({**{n: keys.column(k) for n, k in zip(names, self._on)},
                          "__addr": keys.column("_rowaddr")})
        joined = left.join(right, keys=names, join_type="inner")  # a source row matching n rows patches all n
        if len(set(joined.column("__addr").to_pylist())) != joined.num_rows:
            raise ValueError("merge insert: a dataset row matches more than one source row")
        values = source.drop_columns(self._on)
        patch = values.take(joined.column("__source")).append_column("_rowaddr", joined.column("__addr"))
        by_fragment: Dict[int, List[int]] = {}
        for i, addr in enumerate(patch.column("_rowaddr").to_pylist()):
            by_fragment.setdefault(addr >> 32, []).append(i)
        updated, offsets, fields = [], {}, []
        for fragment_id, rows in sorted(by_fragment.items()):
            fragment = self._ds.get_fragment(fragment_id)
            metadata, fields, matched = fragment.update_columns(
                patch.take(pa.array(rows, pa.int64())), left_on="_rowaddr", with_offsets=True)
            updated.append(metadata)
            offsets[metadata.id] = matched
        operation = LanceOperation.Update(updated_fragments=updated, fields_modified=fields,
                                          update_mode="rewrite_columns", updated_fragment_offsets=offsets or None)
        stats = {"num_inserted_rows": 0, "num_updated_rows": joined.num_rows, "num_deleted_rows": 0}
        if self._uncommitted:
            self._columns_transaction = Transaction(self._ds.version, operation)
            return stats
        if updated:
            LanceDataset.commit(self._ds.uri, operation, read_version=self._ds.version)
            self._ds._refresh_latest("Update")
        return stats

    def _targets(self) -> Tuple[List[str], List[int]]:
        """Where the new data files go, as the native merge takes them: directories and base ids."""
        if self._target_bases is None and not self._target_all_bases:
            return [], []
        plan = _base_plan(self._ds, self._ds.uri, True, "append", None, self._target_bases,
                          self._target_all_bases, self._include_primary) or []
        return [directory for directory, _ in plan], [int(base_id) for _, base_id in plan]

    def execute_uncommitted(self, data_obj, *, schema: Optional[pa.Schema] = None):
        """The merge's files written but nothing committed: (the Transaction that commits it, its
        statistics). Commit it with ``LanceDataset.commit``."""
        from nanolance.lance._transactions import _operation

        self._uncommitted = True
        self._columns_transaction = None
        try:
            stats = self.execute(data_obj, schema=schema)
        finally:
            self._uncommitted = False
        if self._columns_transaction is not None:
            return self._columns_transaction, stats
        read_version, field, message = self._transaction
        operation = _operation(int(field), bytes(message))
        for fragment in getattr(operation, "new_fragments", None) or getattr(operation, "fragments", None) or []:
            fragment.id = 0  # ids are assigned when the transaction commits
        if isinstance(operation, LanceOperation.Update) and operation.update_mode == "rewrite_rows" and \
                not operation.updated_fragment_offsets:
            operation.updated_fragment_offsets = None
        return Transaction(int(read_version), operation), stats


    def _blobs_as_input(self, rows: List[int], name: str, field: pa.Field, dataset=None) -> pa.Array:
        """The blobs of column `name` at scan positions `rows` of ``dataset`` (this builder's when None), as
        the writer takes them: an external blob is its URI (with its range, if it has one), any other blob its
        bytes, a null blob null. A merge that leaves the column out keeps them so. Only the internal blobs'
        bytes are read."""
        ds = self._ds if dataset is None else dataset
        described = ds.take(rows, columns=[name]).column(name).to_pylist()
        n = len(described)
        data, uris, positions, sizes = [None] * n, [None] * n, [None] * n, [None] * n
        internal = [i for i, d in enumerate(described) if d is not None and d["kind"] != _BLOB_KIND_EXTERNAL]
        if internal:
            with native():
                got = ds._take([rows[i] for i in internal], [name], False,
                                     blob_handling=_nanolance.BLOB_BINARY).column(name).to_pylist()
            for i, value in zip(internal, got):
                data[i] = value
        for i, d in enumerate(described):
            if d is not None and d["kind"] == _BLOB_KIND_EXTERNAL:
                uris[i] = d["blob_uri"]
                if d["size"]:  # size 0: the whole object, sized when read
                    positions[i], sizes[i] = d["position"], d["size"]
        storage = field.type.storage_type if isinstance(field.type, pa.ExtensionType) else field.type
        children = {"data": pa.array(data, pa.large_binary()), "uri": pa.array(uris, pa.utf8()),
                    "position": pa.array(positions, pa.uint64()), "size": pa.array(sizes, pa.uint64())}
        struct = pa.StructArray.from_arrays(
            [children[storage.field(k).name].cast(storage.field(k).type) for k in range(storage.num_fields)],
            fields=list(storage), mask=pa.array([d is None for d in described], pa.bool_()))
        return pa.ExtensionArray.from_storage(field.type, struct) if isinstance(field.type, pa.ExtensionType) \
            else struct

    def _fill_missing_columns(self, reader: pa.RecordBatchReader, target: pa.Schema,
                              read_old: bool = True, dataset=None) -> pa.RecordBatchReader:
        """A source with part of the dataset's columns, made whole: a matched row keeps the values
        it has in the columns the source lacks, and an inserted row gets nulls there (as Lance's
        merge of part of the schema does). The values are read from ``dataset`` (this builder's when None)."""
        ds = self._ds if dataset is None else dataset
        source = reader.read_all()
        for k in self._on:
            if k not in source.column_names:
                raise ValueError(f"the source has no key column '{k}'")
        missing = [f.name for f in target if f.name not in source.column_names]
        if not read_old:  # only the keys matter (a delete): the other columns are nulls, whatever matches
            whole = pa.table({f.name: source.column(f.name) if f.name in source.column_names
                              else pa.nulls(source.num_rows, f.type) for f in target})
            return pa.RecordBatchReader.from_batches(whole.schema, whole.to_batches())
        # Each source row's matching dataset rows (their positions in a scan and addresses), by the keys. Null
        # keys match nothing. A source row that matches several rows becomes one row per match, each with that
        # row's own values and address: the merge then replaces each by address, as Lance's does.
        keys = ds.to_table(columns=self._on, with_row_address=True)
        left = pa.table({**{f"k{i}": source.column(k) for i, k in enumerate(self._on)},
                         "__source": pa.array(np.arange(source.num_rows, dtype=np.int64))})
        right = _rows_with_source_keys(
            pa.table({**{f"k{i}": keys.column(k) for i, k in enumerate(self._on)},
                      "__target": pa.array(np.arange(keys.num_rows, dtype=np.int64)),
                      "__address": keys.column("_rowaddr")}), left, len(self._on))
        names = [f"k{i}" for i in range(len(self._on))]
        joined = left.join(right, keys=names, join_type="left outer").sort_by([("__source", "ascending"),
                                                                               ("__target", "ascending")])
        if joined.num_rows != source.num_rows:
            source = source.take(joined.column("__source"))
        at = joined.column("__target")
        matched = at.drop_null()
        if len(matched):
            old = ds.take(matched.to_pylist(), columns=missing)
            for n in missing:  # a blob column comes back as descriptions; the writer takes blobs
                if _is_blob_v2(target.field(n)):
                    blobs = self._blobs_as_input(matched.to_pylist(), n, target.field(n), ds)
                    old = old.set_column(old.schema.get_field_index(n), n, blobs)
        else:
            old = pa.table({n: pa.array([], target.field(n).type) for n in missing})
        # Row i of `old` belongs to the i-th matched source row; the others take null.
        import pyarrow.compute as pc
        valid = pc.is_valid(at)
        position = pc.subtract(pc.cumulative_sum(pc.cast(valid, pa.int64())), 1)
        pick = pc.if_else(valid, position, pa.scalar(None, pa.int64()))
        if self._insert_all and at.null_count:
            for n in missing:
                if not target.field(n).nullable:
                    raise OSError(
                        "Append with different schema: fields did not match, "
                        f"missing=[{n}], unexpected=[]"
                    )
        columns = {f.name: source.column(f.name) if f.name in source.column_names else old.column(f.name).take(pick)
                   for f in target}
        columns[_ROW_ADDRESS_COLUMN] = joined.column("__address").cast(pa.uint64())
        whole = pa.table(columns)
        return pa.RecordBatchReader.from_batches(whole.schema, whole.to_batches())


class DatasetOptimizer:
    """Mirrors ``lance.dataset.DatasetOptimizer``: compaction."""

    def __init__(self, dataset: LanceDataset):
        self._ds = dataset

    def compact_files(self, *, target_rows_per_fragment: Optional[int] = None, max_rows_per_group=None,
                      max_bytes_per_file=None, materialize_deletions: Optional[bool] = None,
                      materialize_deletions_threshold: Optional[float] = None, num_threads=None, batch_size=None,
                      reindex: bool = True, max_source_fragments: Optional[int] = None,
                      max_source_rows: Optional[int] = None, max_source_bytes: Optional[int] = None,
                      excluded_fragment_ids=None, defer_index_remap: bool = False, **kwargs):
        """Rewrite small fragments (and those with many deleted rows) into fewer, larger ones. The
        indexes that covered the rewritten rows take them back, as Lance's compaction remaps its
        indexes (a second version; nanolance's `reindex=False` leaves them covering fewer fragments)."""
        from nanolance.lance.optimize import CompactionMetrics

        _warn_mixed_format(self._ds._info, self._ds._uri)
        with native():
            metrics, _ = _nanolance._ds_compact_files(
                self._ds.uri, int(target_rows_per_fragment or 1024 * 1024),
                True if materialize_deletions is None else bool(materialize_deletions),
                0.1 if materialize_deletions_threshold is None else float(materialize_deletions_threshold),
                bool(reindex), *(None if v is None else int(v)
                                 for v in (max_source_fragments, max_source_rows, max_source_bytes)),
                sorted({int(i) for i in (excluded_fragment_ids or [])}), int(max_bytes_per_file or 0),
                int(batch_size or 0), bool(defer_index_remap), self._ds._version)
        self._ds._refresh_latest("Rewrite")
        return CompactionMetrics(**{k: int(v) for k, v in metrics.items() if not k.startswith("indexes_")})

    def enable_auto_cleanup(self, auto_cleanup_config, **kwargs) -> None:
        """Clean up old versions after commits, as ``lance.auto_cleanup.*`` in the config asks: every
        ``interval`` versions, the versions older than ``older_than_seconds``."""
        self._ds.update_config({
            "lance.auto_cleanup.interval": str(auto_cleanup_config["interval"]),
            "lance.auto_cleanup.older_than": f"{auto_cleanup_config['older_than_seconds']}s",
        })

    def disable_auto_cleanup(self, **kwargs) -> None:
        self._ds.delete_config_keys(["lance.auto_cleanup.interval", "lance.auto_cleanup.older_than"])

    def optimize_indices(self, *, num_indices_to_merge: Optional[int] = None, index_names=None, retrain: bool = False,
                         **kwargs):
        """Fold rows the indexes do not cover yet into them, as pylance's optimize_indices does: the last
        `num_indices_to_merge` (default 1) segments of each index are replaced by one covering their
        fragments and every uncovered one (0: a new segment over the uncovered fragments alone), with
        the index's parameters -- a vector index keeps its trained model unless `retrain`."""
        unknown = sorted(set(kwargs) - {"num_threads"})
        if unknown:
            raise unsupported(f"optimize_indices options {unknown}")
        names = [index_names] if isinstance(index_names, str) else list(index_names or [])
        names = self._without_covered_indices(names)
        if names is None:
            return
        untrained = self._train_untrained(names)
        if untrained:  # still too few rows: left as recorded, as Lance 15 leaves them
            names = [n for n in (names or self._index_names()) if n not in untrained]
            if not names:
                return
        with native():
            _nanolance._ds_optimize_indices(self._ds.uri, names,
                                            None if num_indices_to_merge is None else int(num_indices_to_merge),
                                            bool(retrain), self._ds._version)
        self._ds._refresh_latest("CreateIndex")


    def _without_covered_indices(self, names: List[str]) -> Optional[List[str]]:
        """Lance 15 rebuilds no index that declares covering fields: no builder writes the carried values
        (optimize.rs). An index named in ``index_names`` is refused; otherwise each such index is skipped,
        with Lance's warning. The names to optimize (all of them: ``[]``), or None when none is left."""
        if _nanolance.get_compat() != "lance15":
            return names
        with native():
            indices = _nanolance._ds_list_indices(self._ds.uri, self._ds._version)
        covered = {i["name"]: list(i["covering_field_ids"]) for i in indices if i["covering_field_ids"]}
        for name in names:
            if name in covered:
                raise OSError(f"LanceError(Index): Optimizing index '{name}' is not supported: it declares covering "
                              f"fields {covered[name]}, which no index builder writes or preserves yet")
        if names or not covered:
            return names
        for name, fields in covered.items():
            warnings.warn(f"Skipping index '{name}': it declares covering fields {fields}, which no index builder "
                          f"writes or preserves yet.")
        rest = [n for n in self._index_names() if n not in covered and not n.startswith("__")]
        return rest or None

    def _index_names(self) -> List[str]:
        with native():
            indices = _nanolance._ds_list_indices(self._ds.uri, self._ds._version)
        return list(dict.fromkeys(i["name"] for i in indices))

    def _train_untrained(self, names: List[str]) -> set:
        """Lance 15 records a vector index it cannot train yet (``train=False``, or too few vectors for its
        codebook) as a definition without files; optimize trains it once the table has the rows
        (create.rs ``should_train_index``), the partition count from its target_partition_size. Trains
        each such index that now can be; returns the names of those that still cannot."""
        ds = self._ds
        with native():
            indices = _nanolance._ds_list_indices(ds.uri, ds._version)
        waiting = set()
        for index in indices:
            if (names and index["name"] not in names) or not _untrained_vector_index(ds.uri, index):
                continue
            details = _vector_index_details(bytes(index["details"]))
            column = index["fields"][0]
            compression = details.get("compression", {})
            minimum = 1 << compression["num_bits"] if compression.get("type") == "pq" else 1
            quoted = ".".join(f"`{part}`" for part in column.split("."))
            vectors = ds.count_rows(filter=f"{quoted} IS NOT NULL")
            if vectors < minimum:
                waiting.add(index["name"])
                continue
            ds.create_index(column, index["type"], name=index["name"], replace=True,
                            **_definition_options(details))
        return waiting


def _untrained_vector_index(uri: str, index: dict) -> bool:
    """A vector index segment Lance 15 recorded without training: no fragments and no index file."""
    return (index["type_url"] == "/lance.index.pb.VectorIndexDetails" and not index["fragment_ids"]
            and not os.path.exists(os.path.join(uri, "_indices", index["uuid"], "index.idx")))


def _definition_options(details: dict) -> dict:
    """create_index options that rebuild the definition a vector index's details record."""
    options = {"metric": details["metric_type"].lower()}
    compression = details.get("compression", {})
    if compression.get("type") == "pq":
        options.update(num_sub_vectors=compression["num_sub_vectors"], num_bits=compression["num_bits"])
    elif compression.get("type") in ("sq", "rq"):
        options["num_bits"] = compression["num_bits"]
    if "hnsw" in details:
        options.update(m=details["hnsw"]["max_connections"], ef_construction=details["hnsw"]["construction_ef"],
                       max_level=details["hnsw"]["max_level"])
    if "target_partition_size" in details:
        options["target_partition_size"] = details["target_partition_size"]
    return options


class IndexSegmentDescription:
    """One segment of an index. Mirrors ``lance.indices.IndexSegmentDescription``."""

    def __init__(self, **fields):
        self.__dict__.update(fields)

    def __repr__(self) -> str:
        return f"IndexSegmentDescription(uuid={self.uuid!r}, fragment_ids={sorted(self.fragment_ids)})"


@dataclasses.dataclass
class FieldStatistics:
    """Statistics about a field in the dataset"""

    id: int  #: id of the field
    bytes_on_disk: int  #: (possibly compressed) bytes on disk used to store the field


@dataclasses.dataclass
class DataStatistics:
    """Statistics about the data in the dataset"""

    fields: List[FieldStatistics]  #: Statistics about the fields in the dataset


class DatasetStats(TypedDict):
    num_deleted_rows: int
    num_fragments: int
    num_small_files: int


class LanceStats:
    """Statistics about a LanceDataset."""

    def __init__(self, dataset: "LanceDataset"):
        self._ds = dataset

    def dataset_stats(self, max_rows_per_group: int = 1024) -> DatasetStats:
        fragments = self._ds._info["fragments"]
        return {
            "num_deleted_rows": sum(f["deleted_rows"] for f in fragments),
            "num_fragments": len(fragments),
            "num_small_files": sum(1 for f in fragments if f["physical_rows"] < max_rows_per_group),
        }

    def index_stats(self, index_name: str) -> Dict[str, Any]:
        return _index_statistics(self._ds, index_name)

    def data_stats(self) -> DataStatistics:
        with native():
            stats = _nanolance._ds_data_stats(self._ds._uri, self._ds._version)
        return DataStatistics(fields=[FieldStatistics(id=i, bytes_on_disk=b) for i, b in stats])


_JSON_TARGET_NAMES = {1: "boolean", 2: "int64", 3: "float64", 4: "utf8", 5: "large_binary"}

_VECTOR_METRICS = {0: "L2", 1: "COSINE", 2: "DOT", 3: "HAMMING"}
_VECTOR_COMPRESSION = {4: "pq", 5: "sq", 6: "rq"}  # 8, FlatCompression: no compression key


def _vector_index_details(raw: bytes) -> dict:
    """VectorIndexDetails (lance index.proto) as pylance's ``details``: metric_type (1); target_partition_size
    (2) when set; hnsw (3: max_connections, construction_ef, max_level); compression (4 pq: num_bits,
    num_sub_vectors; 5 sq: num_bits; 6 rq: num_bits, rotation_type). The runtime hints (9) are added apart.
    An index Lance 15 recorded without training has these and no files."""
    from nanolance.lance._transactions import _fields

    out: dict = {"metric_type": "L2"}
    for number, _, value in _fields(raw):
        if number == 1:
            out["metric_type"] = _VECTOR_METRICS.get(value, str(value))
        elif number == 2 and value:
            out["target_partition_size"] = value
        elif number == 3:
            sub = {n: v for n, _, v in _fields(value)}
            out["hnsw"] = {"max_connections": sub.get(1, 0), "construction_ef": sub.get(2, 0),
                           "max_level": sub.get(3, 0)}
        elif number in _VECTOR_COMPRESSION:
            sub = {n: v for n, _, v in _fields(value)}
            kind = _VECTOR_COMPRESSION[number]
            compression = {"type": kind, "num_bits": sub.get(1, 0)}
            if kind == "pq":
                compression["num_sub_vectors"] = sub.get(2, 0)
            elif kind == "rq":
                compression["rotation_type"] = "matrix" if sub.get(2, 0) == 1 else "fast"
            out["compression"] = compression
    return out


def _json_index_details(raw: bytes) -> dict:
    """JsonIndexDetails (lance index.proto): the path (field 1); the target's details (field 2, an Any), which
    a BTREE target leaves empty; the recorded target type (field 3, Lance 15), which pylance 15 shows as
    ``target_data_type`` and pylance 12 does not know -- so it is shown under the lance15 profile; and the
    target_index_version (field 4), which neither shows."""
    def varint(i: int) -> Tuple[int, int]:
        value, shift = 0, 0
        while True:
            byte = raw[i]
            i += 1
            value |= (byte & 0x7F) << shift
            shift += 7
            if byte < 0x80:
                return value, i

    fields: Dict[int, Any] = {}
    i = 0
    while i < len(raw):
        key, i = varint(i)
        if key & 7 == 0:
            fields[key >> 3], i = varint(i)
        elif key & 7 == 2:
            size, i = varint(i)
            fields[key >> 3] = raw[i:i + size]
            i += size
        else:
            raise ValueError("JsonIndexDetails: unexpected protobuf field")
    out = {"path": fields.get(1, b"").decode("utf-8"), "target_details": {}}
    recorded = fields.get(3, 0)
    if recorded and _nanolance.get_compat() == "lance15" and recorded in _JSON_TARGET_NAMES:
        out["target_data_type"] = _JSON_TARGET_NAMES[recorded]
    return out


def _index_statistics(ds: "LanceDataset", index_name: str) -> Dict[str, Any]:
    """Lance's index_statistics: per-segment details from the index files, coverage from the manifest."""
    with native():
        segments = [i for i in _nanolance._ds_list_indices(ds._uri, ds._version) if i["name"] == index_name]
    if not segments:
        raise KeyError(f'Index "{index_name}" not found')
    details = [_segment_statistics(ds, s) for s in segments]
    kind = details[0].get("index_type") if details and isinstance(details[0].get("index_type"), str) else None
    if kind is None:
        kind = segments[0]["type"] if segments[0]["type_url"] else "N/A"
        kind = "BTree" if kind == "Json" else kind
    live = {f["id"]: f["physical_rows"] - f["deleted_rows"] for f in ds._info["fragments"]}
    per_delta = [sum(live[i] for i in s["fragment_ids"] if i in live) for s in segments]
    covered = [i for s in segments for i in s["fragment_ids"] if i in live]
    indexed_rows = sum(per_delta)
    created = [s["created_at"] for s in segments if s["created_at"]]
    return {
        "index_type": kind,
        "name": index_name,
        "num_indices": len(segments),
        "num_segments": len(segments),
        "indices": details,
        "segments": [dict(d) for d in details],
        "num_indexed_fragments": len(set(covered)),
        "num_indexed_rows": indexed_rows,
        "num_unindexed_fragments": len(live) - len(set(covered)),
        "num_unindexed_rows": sum(live.values()) - indexed_rows,
        "num_indexed_rows_per_delta": per_delta,
        "updated_at_timestamp_ms": max(created) if created else None,
    }


def _scalar_display(value) -> Optional[str]:
    """A value as DataFusion's ScalarValue displays it (what a BTree's statistics print)."""
    if value is None:
        return None
    if isinstance(value, bool):
        return "true" if value else "false"
    if isinstance(value, (float, np.floating)):
        if np.isnan(value):
            return "NaN"
        if np.isinf(value):
            return "inf" if value > 0 else "-inf"
        return np.format_float_positional(value, trim="-")
    if isinstance(value, bytes):  # DataFusion's Binary: the first 10 bytes in hex, then ... when longer
        return value[:10].hex() + ("..." if len(value) > 10 else "")
    return str(value)


def _segment_statistics(ds: "LanceDataset", segment: dict) -> Dict[str, Any]:
    """One index segment's own statistics, as Lance's index of that type reports them."""
    import json

    directory = os.path.join(ds._uri, "_indices", segment["uuid"])
    kind = segment["type"]

    def metadata(name: str) -> Dict[bytes, bytes]:
        with native():
            return _nanolance._file_info(os.path.join(directory, name))[4]

    def rows(name: str) -> int:
        with native():
            return int(_nanolance._file_info(os.path.join(directory, name))[0])

    try:
        if kind in ("IVF_FLAT", "IVF_PQ", "IVF_HNSW_SQ", "IVF_SQ", "IVF_HNSW_PQ", "IVF_HNSW_FLAT", "IVF_RQ"):
            return _vector_statistics(ds, segment, directory)
        if kind == "ZoneMap":
            meta = metadata("zonemap.lance")
            return {"rows_per_zone": int(meta[b"rows_per_zone"]), "num_zones": rows("zonemap.lance")}
        if kind == "BloomFilter":
            meta = metadata("bloomfilter.lance")
            return {"type": "BloomFilter", "num_blocks": rows("bloomfilter.lance"),
                    "number_of_items": int(meta[b"bloomfilter_item"]),
                    "probability": float(meta[b"bloomfilter_probability"])}
        if kind in ("BTree", "Json"):  # a JSON index is a BTree over the values at its path
            table = pa.table(_nanolance._file_read(os.path.join(directory, "page_lookup.lance"), None, 0, -1))
            mins, maxs = table.column(0).to_pylist(), table.column(1).to_pylist()
            # Lance's statistics (btree.rs): the first page that is not all-null, and the last page's max; a
            # null value prints as NULL, and N/A when every page is all-null.
            start = next((k for k, (lo, hi) in enumerate(zip(mins, maxs)) if lo is not None or hi is not None),
                         len(mins))
            if pa.types.is_floating(table.schema.field(0).type):
                np_type = table.schema.field(0).type.to_pandas_dtype()
                mins = [None if v is None else np_type(v) for v in mins]
                maxs = [None if v is None else np_type(v) for v in maxs]
            shown = (lambda v: "NULL" if v is None else _scalar_display(v))
            return {"min": shown(mins[start]) if start < len(mins) else "N/A",
                    "max": shown(maxs[-1]) if start < len(mins) else "N/A",
                    "num_pages": len(mins)}
        if kind in ("Bitmap", "LabelList"):
            stats = metadata("bitmap_page_lookup.lance").get(b"lance:index_stats")
            if stats is not None:
                return json.loads(stats)
            return {"num_bitmaps": rows("bitmap_page_lookup.lance")}
        if kind == "Inverted":
            meta = metadata("metadata.lance")
            params = json.loads(meta.get(b"params", b"{}"))
            parts = json.loads(meta.get(b"partitions", b"[]"))
            return {"params": params,
                    "num_tokens": sum(rows(f"part_{p}_invert.lance") for p in parts),
                    "num_docs": sum(rows(f"part_{p}_docs.lance") for p in parts)}
        if kind == "NGram":
            return {"num_ngrams": rows("ngram_postings.lance")}
    except (OSError, ValueError, KeyError):
        pass
    return {}


def _vector_statistics(ds: "LanceDataset", segment: dict, directory: str) -> Dict[str, Any]:
    import json

    with native():
        model = _nanolance._vector_index_model(directory)
    index_meta = json.loads(model["index_metadata"] or "{}")
    kind = index_meta.get("type", segment["type"])
    metric = index_meta.get("distance_type", "l2")
    sub: Dict[str, Any] = {}
    if model["sub_index_metadata"]:
        for item in json.loads(model["sub_index_metadata"]):
            if item:
                sub.update(json.loads(item))
                break
    for item in json.loads(model["storage_metadata"] or "[]"):
        sub.update(json.loads(item) if isinstance(item, str) else item)
        break
    sub_kind = kind.split("_")[-1]
    sub["index_type"] = "HNSW" if "HNSW" in kind else ("FLAT" if sub_kind == "FLAT" else sub_kind)
    sub["metric_type"] = "l2" if sub_kind == "PQ" and metric == "cosine" else metric
    for key in ("codebook_position", "codebook", "codebook_tensor"):
        sub.pop(key, None)
    include = os.environ.get("LANCE_INCLUDE_VECTOR_CENTROIDS", "true").strip().lower()
    return {
        "index_type": kind,
        "uuid": segment["uuid"],
        "uri": os.path.join(directory, "index.idx"),
        "metric_type": metric,
        "num_partitions": len(model["partition_sizes"]),
        "sub_index": sub,
        "partitions": [{"size": int(n)} for n in model["partition_sizes"]],
        "centroids": None if include in ("0", "false", "no", "off") else model["centroids"],
        "loss": model["loss"],
        "index_file_version": "V3",
    }


class VectorIndexReader:
    """Reads the partitions of a vector index. Mirrors ``lance.dataset.VectorIndexReader``: ``read_partition``
    returns one partition's rows as a table -- ``_rowid``, and with ``with_vector`` the storage column
    (``flat`` for IVF_FLAT and IVF_HNSW_FLAT, ``__pq_code`` for IVF_PQ and IVF_HNSW_PQ, ``__sq_code`` for
    IVF_SQ and IVF_HNSW_SQ) -- in the order the index stores them."""

    def __init__(self, dataset: "LanceDataset", index_name: str):
        segments = [i for i in dataset.list_indices() if i["name"] == index_name]
        if not segments:
            raise KeyError(f'Index "{index_name}" not found')
        description = next(d for d in dataset.describe_indices() if d.name == index_name)
        if description.type_url != "/lance.index.pb.VectorIndexDetails":
            raise ValueError(f"Index {index_name} is not vector index")
        self._dir = os.path.join(dataset._uri, "_indices", segments[0]["uuid"])
        with native():
            self._partitions = _nanolance._vector_index_partition(self._dir, 0, False)["partitions"]

    def num_partitions(self) -> int:
        return self._partitions

    def read_partition(self, partition_id: int, with_vector: bool = False) -> pa.Table:
        if not 0 <= partition_id < self._partitions:
            raise IndexError(f"Partition id {partition_id} is out of range, "
                             f"expected 0 <= partition_id < {self._partitions}")
        with native():
            part = _nanolance._vector_index_partition(self._dir, partition_id, with_vector)
        arrays = [pa.array(np.frombuffer(part["ids"], dtype=np.uint64).copy())]
        fields = [pa.field("_rowid", pa.uint64())]
        if with_vector:
            width, column = part["width"], part["column"]
            if column == "flat" and not part["uint8"]:
                values = pa.array(np.frombuffer(part["values"], dtype=np.float32).copy())
                arrays.append(pa.FixedSizeListArray.from_arrays(values, width))
                fields.append(pa.field(column, pa.list_(pa.float32(), width), nullable=False))
            else:
                values = pa.array(np.frombuffer(part["values"], dtype=np.uint8).copy())
                arrays.append(pa.FixedSizeListArray.from_arrays(values, width))
                fields.append(pa.field(column, pa.list_(pa.uint8(), width)))
        return pa.Table.from_arrays(arrays, schema=pa.schema(fields))


class IndexDescription:
    """An index of a dataset, its segments together. Mirrors ``lance.indices.IndexDescription``."""

    def __init__(self, **fields):
        self.__dict__.update(fields)

    def __repr__(self) -> str:
        return (f"IndexDescription(name={self.name!r}, type_url={self.type_url!r}, "
                f"num_rows_indexed={self.num_rows_indexed}, fields={self.fields}, "
                f"field_names={self.field_names}, num_segments={len(self.segments)}, "
                f"total_size_bytes={self.total_size_bytes})")


def _restore_dataset(state) -> "LanceDataset":
    ds = LanceDataset.__new__(LanceDataset)
    ds.__setstate__(state)
    return ds



class LanceScanner(pa.dataset.Scanner):
    """A configured read. Mirrors ``lance.LanceScanner``."""

    def __init__(self, ds: LanceDataset, columns=None, filter=None, limit=None, offset=None, nearest=None,
                 batch_size=None, fragments=None, full_text_query=None, with_row_id=False, with_row_address=False,
                 include_deleted_rows=None, order_by=None, substrait_filter=None, scan_stats_callback=None,
                 blob_handling=None, use_scalar_index=None, prefilter=None, fast_search=None,
                 disable_scoring_autoprojection=None, batch_size_bytes=None, index_segments=None,
                 row_addr_allowlist=None, row_addr_blocklist=None, late_materialization=None, **ignored):
        self._args = {k: v for k, v in locals().items() if k not in ("self", "ds", "ignored", "__class__")}
        self._args.update(ignored)
        # order_by: the scan without limit and offset (and with the sort columns), sorted, then sliced.
        self._order_by = _orderings(ds, order_by)
        if self._order_by:
            if nearest is not None or full_text_query is not None:
                raise unsupported("order_by with a vector or full-text search")
            if isinstance(columns, dict):
                raise unsupported("order_by with a {alias: column} projection")
            self._unsorted = dict(
                columns=columns, filter=filter, fragments=fragments, with_row_id=with_row_id,
                with_row_address=with_row_address, blob_handling=blob_handling, use_scalar_index=use_scalar_index,
                substrait_filter=substrait_filter, include_deleted_rows=include_deleted_rows)
        self._batch_size_bytes = None if batch_size_bytes is None else int(batch_size_bytes)
        # With a projection, `_distance` / `_score` come back only where named (Lance's
        # disable_scoring_autoprojection); otherwise after the named columns.
        self._no_score_autoprojection = bool(disable_scoring_autoprojection) and columns is not None
        self._nearest = None if nearest is None else _nearest_query(ds, nearest, limit)
        # with_index_segments: search these index segments (by UUID) of the vector index and nothing else.
        self._index_segments = [uuid.UUID(str(s)).bytes for s in index_segments or []]
        if self._nearest is not None and fragments is not None and not prefilter:
            # A fragment scan of an ANN search needs its filter applied before the search.
            raise ValueError("This operation is not supported for fragment scan")
        self._prefilter = bool(prefilter)
        self._fast_search = bool(fast_search)
        self._fts = None if full_text_query is None else _fts_query_json(full_text_query)
        if self._fts is not None and self._nearest is not None:
            raise unsupported("hybrid (vector and full-text) search")
        if substrait_filter is not None:
            raise unsupported("substrait filters")
        if include_deleted_rows and not (with_row_id or (columns is not None and "_rowid" in list(columns))):
            raise ValueError("include_deleted_rows is set but with_row_id is false")
        if include_deleted_rows and (nearest is not None or full_text_query is not None):
            raise ValueError("Cannot include deleted rows in a vector or full-text search")
        self._include_deleted = bool(include_deleted_rows)
        # A full-text query as the filter (Lance's query filter: `filter=MatchQuery(...)`, or a dict of
        # `search_filter` and `expr_filter`). With a vector search and prefilter, the search runs over the
        # rows it matches; without prefilter, the k nearest are kept where they match. Errors are Lance's,
        # raised when the scan runs.
        filter, self._search_filter = _search_filter_parts(filter)
        self._search_filter_error = None
        if self._search_filter is not None:
            from nanolance.lance.query import MatchQuery

            if self._nearest is None and self._fts is None:
                self._search_filter_error = ValueError(
                    "Invalid user input: Query filter can only be used with full text search or vector search")
            elif self._nearest is None:
                raise unsupported("a full-text query filter with a full-text search")
            elif not self._prefilter and not isinstance(self._search_filter, MatchQuery):
                self._search_filter_error = ValueError(
                    "Not supported: Only Match queries are supported currently when using FTS as a post-filter")
        self._filter = _filter_sql(filter)
        # A filter on _rowid / _rowaddr is evaluated here, over the rows the scan returns with their
        # addresses, before limit and offset (the scan cannot push it down).
        self._post_filter = None
        if _references_row_ids(self._filter):
            if self._nearest is not None or self._fts is not None:
                raise unsupported("a filter on _rowid or _rowaddr with a vector or full-text search")
            self._post_filter, self._filter = self._filter, None
        self._blob_handling = _blob_mode(blob_handling)
        if offset is not None and int(offset) < 0:
            raise ValueError("Offset must be non-negative")
        if limit is not None and int(limit) < 0:
            raise ValueError("Limit must be non-negative")
        self._ds = ds
        # A projection with SQL expressions: the scan reads the columns they name, and the table is
        # projected after limit and offset (see to_table).
        self._expressions = columns if _has_expressions(columns) else None
        if self._expressions is not None:
            columns = _normalize_columns(columns)
        self._columns = columns
        self._names = _normalize_columns(columns)
        # Lance's system columns, named in the projection, come back where they were named.
        self._asked_row_id = bool(with_row_id)  # before `_rowid` in the names turns it on
        self._asked_row_address = bool(with_row_address)  # before `_rowaddr` in the names turns it on
        self._order = None
        self._row_offset = False
        if self._names is not None and any(n in _SYSTEM_COLUMNS for n in self._names):
            self._order = list(self._names)
            with_row_id = with_row_id or "_rowid" in self._names
            with_row_address = with_row_address or "_rowaddr" in self._names
            self._row_offset = "_rowoffset" in self._names
            self._row_versions = [n for n in self._names if n in _VERSION_COLUMNS]
            self._address_requested = with_row_address
            if self._row_versions and ds.has_stable_row_ids:
                with_row_address = True  # the versions are found by address
            self._names = [n for n in self._names if n not in _SYSTEM_COLUMNS]
            if not self._names and not (with_row_id or with_row_address):
                with_row_address = True  # something to count rows by; not returned
        if self._fts is not None and self._names is not None and "_score" in self._names:
            # The score, named in the projection, comes back where it was named.
            if self._order is None:
                self._order = list(self._names)
            self._names = [n for n in self._names if n != "_score"]
        # A nested field (`s.x`, `` `meta-data`.`id` ``) or a differently cased name: its top-level
        # column is read, and the field comes back under the name as given.
        self._nested = {}
        if self._names is not None:
            requested = list(self._order if self._order is not None else self._names)
            schema = ds._data_schema
            read = []
            for n in self._names:
                path = None if n in schema.names else _resolve_path(schema, n)
                if path is not None:
                    self._nested[n] = path
                    n = path[0]
                if n not in read:
                    read.append(n)
            if self._nested:
                self._names = read
                if self._order is None:
                    self._order = requested
        self._limit = None if limit is None else int(limit)
        self._offset = 0 if offset is None else int(offset)
        self._batch_size = batch_size
        self._fragment_ids = None if fragments is None else [int(getattr(f, "fragment_id", f)) for f in fragments]
        self._with_row_id = bool(with_row_id)
        # A full-text post-filter matches the k nearest by row address.
        self._with_row_address = bool(with_row_address) or (self._search_filter is not None and not self._prefilter)
        self._use_scalar_index = use_scalar_index is not False
        # Row-address masks (serialize_row_addrs bytes): the native scan decodes them and applies them
        # before the filter, the range and any ranking; offset and limit then count the rows they allow.
        self._mask = {"row_addr_allowlist": None if row_addr_allowlist is None else bytes(row_addr_allowlist),
                      "row_addr_blocklist": None if row_addr_blocklist is None else bytes(row_addr_blocklist)}
        self._masked = any(v is not None for v in self._mask.values())
        if late_materialization is not None and not isinstance(late_materialization, (bool, list)):
            raise ValueError("late_materialization must be a bool or a list of strings")
        if isinstance(late_materialization, list) and not all(isinstance(c, str) for c in late_materialization):
            raise ValueError("late_materialization must be a bool or a list of strings")
        self._late_materialization = late_materialization

    def _read_with_deleted(self) -> pa.Table:
        """Every physical row, deleted ones too -- those with a null `_rowid`, as Lance returns them."""
        import pyarrow.compute as pc

        length = -1 if self._limit is None else self._limit
        note_data_files(self._ds)
        with native():
            table = pa.table(_nanolance._ds_scan(self._ds.uri, self._ds.version, self._names, self._fragment_ids,
                                                 self._offset, length, True, True, False, self._filter,
                                                 self._blob_handling, False, True, **self._mask))
            live = pa.table(_nanolance._ds_scan(self._ds.uri, self._ds.version, [], self._fragment_ids, 0, -1,
                                                False, True, False, None, 0, False))
        alive = pc.is_in(table.column("_rowaddr"), value_set=live.column("_rowaddr").combine_chunks())
        rowid = pc.if_else(alive, table.column("_rowid"), pa.scalar(None, pa.uint64()))
        table = table.set_column(table.schema.get_field_index("_rowid"), "_rowid", rowid)
        if not self._with_row_address:
            table = table.drop_columns(["_rowaddr"])
        return table

    def _filter_columns(self) -> List[str]:
        sql = self._filter or ""
        return [n for n in self._ds._data_schema.names
                if re.search(r"(?<![A-Za-z0-9_])" + re.escape(n) + r"(?![A-Za-z0-9_])", sql)]

    def _late_columns(self) -> List[str]:
        """Columns fetched after the filter, by row address (late_materialization=True, a list of
        names, or None for Lance's default per column). Only a filtered projection without row id or row address is read this way; the filter's
        own columns always come first, so they are never late."""
        lm = self._late_materialization
        if (lm is not None and not lm) or self._filter is None or self._include_deleted or self._masked \
                or self._with_row_id or self._with_row_address or self._nearest is not None \
                or self._fts is not None or self._order_by:
            return []
        filter_cols = self._filter_columns()
        names = [n for n in self._scan_names() if n not in filter_cols]
        if lm is None:
            # The default reads early. Lance's heuristic (late for columns of 10+ bytes) was measured here:
            # nanolance's scan is fast enough that a take by address afterwards loses -- 1.2x slower at
            # 0.005% selectivity, ~3x at 10% and more, a win (0.88x) only around 1% of wide 2 KB strings
            # (notes/tasks/SMALL_ITEMS_2.md, "Performance review"). An explicit True / column list still
            # reads late.
            return []
        return [n for n in names if lm is True or n in lm]

    def _scan_names(self) -> List[str]:
        return list(self._names) if self._names is not None else list(self._ds._data_schema.names)

    def _read_late(self, late: List[str]) -> pa.Table:
        eager = [n for n in self._scan_names() if n not in late]
        length = -1 if self._limit is None else self._limit
        note_data_files(self._ds)
        with native():
            head = pa.table(_nanolance._ds_scan(self._ds.uri, self._ds.version, eager, self._fragment_ids,
                                                self._offset, length, False, True, False, self._filter,
                                                self._blob_handling, self._use_scalar_index, **self._mask))
        addrs = head.column("_rowaddr").to_numpy()
        if not any(n in _SYSTEM_COLUMNS for n in late) and (addrs.size < 2 or bool(np.all(addrs[1:] > addrs[:-1]))):
            # A scan's addresses come sorted and distinct: take them as they are (no Python sort, no set).
            blob = _nanolance.BLOB_DESCRIPTIONS if self._blob_handling is None else self._blob_handling
            note_data_files(self._ds)
            with native():
                taken = pa.table(_nanolance._ds_take(self._ds._uri, self._ds._version, addrs.tolist(), late, False,
                                                     False, True, blob))
        else:
            taken = self._ds._take(addrs.tolist(), late, addresses=True, blob_handling=self._blob_handling)
        return pa.table({n: (taken.column(n) if n in late else head.column(n)) for n in self._scan_names()})

    def _restrict_to_indexed_fragments(self) -> None:
        """fast_search on a filtered scan: when the filter is answered through scalar indexes (Lance's
        index expression, which the explain lines name), only the fragments every one of those indexes
        covers are read, as Lance skips the unindexed ones. Without such an index nothing changes."""
        if not self._fast_search or self._filter is None or not self._use_scalar_index or \
                getattr(self, "_fast_fragments_done", False):
            return
        self._fast_fragments_done = True
        with native():
            lines = _nanolance._ds_explain_filter(self._ds.uri, self._ds.version, self._filter)
        used = set(re.findall(r"@([^\s(@\]]+)\(", " ".join(l for l in lines if "ScalarIndexQuery" in l)))
        if not used:
            return
        covered = None
        for index in self._ds.list_indices():
            if index["name"] in used:
                covered = set(index["fragment_ids"]) if covered is None else covered & set(index["fragment_ids"])
        if covered is None:
            return
        ids = [f.fragment_id for f in self._ds.get_fragments()] if self._fragment_ids is None else self._fragment_ids
        self._fragment_ids = [i for i in ids if i in covered]

    def _read(self, stream: bool):
        self._restrict_to_indexed_fragments()
        if self._include_deleted:
            return self._read_with_deleted()
        late = self._late_columns()
        if late:
            return self._read_late(late)
        if self._filter is None and not self._masked:
            n = self._ds.count_rows() if self._fragment_ids is None else sum(
                self._ds.get_fragment(i).count_rows() for i in self._fragment_ids
            )
            offset = min(self._offset, n)
        else:
            offset = self._offset
        length = -1 if self._limit is None else self._limit
        if self._names is not None and not self._names and not (self._with_row_id or self._with_row_address):
            self._drop_rowaddr = True
            note_data_files(self._ds)
            with native():
                return _nanolance._ds_scan(self._ds.uri, self._ds.version, [], self._fragment_ids, offset, length,
                                           False, True, stream, self._filter, self._blob_handling,
                                           self._use_scalar_index, **self._mask)
        note_data_files(self._ds)
        with native():
            return _nanolance._ds_scan(self._ds.uri, self._ds.version, self._names, self._fragment_ids, offset,
                                       length, self._with_row_id, self._with_row_address, stream, self._filter,
                                       self._blob_handling, self._use_scalar_index, **self._mask)

    _drop_rowaddr = False
    _address_requested = False
    _row_versions: List[str] = []

    def _shape(self, table: pa.Table) -> pa.Table:
        if self._drop_rowaddr:
            # No columns asked for: the rows, without any column.
            return pa.table({"_": pa.nulls(table.num_rows)}).drop_columns(["_"])
        if self._row_offset:
            first = self._offset
            if self._fragment_ids is not None:
                starts, at = {}, 0
                for f in self._ds._info["fragments"]:
                    starts[f["id"]] = at
                    at += int(f["physical_rows"]) - int(f["deleted_rows"])
                first += starts[self._fragment_ids[0]] if len(self._fragment_ids) == 1 else 0
            table = table.append_column("_rowoffset", pa.array(np.arange(first, first + table.num_rows, dtype=np.uint64)))
        for column in self._row_versions:
            table = table.append_column(column, self._ds._row_versions(table.num_rows, table, column, scan=True))
        if self._row_versions and self._ds.has_stable_row_ids and not self._address_requested \
                and "_rowaddr" in table.column_names:
            table = table.drop_columns(["_rowaddr"])
        for name, path in self._nested.items():
            import pyarrow.compute as pc

            column = table.column(path[0])
            for part in path[1:]:
                column = pc.struct_field(column, part)
            table = table.append_column(name, column)
        if self._order is not None:
            # Row id columns asked for by flag rather than named in the projection come last.
            extra = [c for c in ("_rowid", "_rowaddr") if c in table.column_names and c not in self._order
                     and (self._nested or (c == "_rowid" and self._with_row_id)
                          or (c == "_rowaddr" and self._address_requested))]
            return table.select(self._order + extra)
        if self._names is not None:
            table = table.select(self._names + [c for c in ("_rowid", "_rowaddr") if c in table.column_names])
        table = _rename(table, self._columns)
        meta = self._ds._info["schema_metadata"]
        if meta and table.schema.metadata != meta:
            table = table.replace_schema_metadata(meta)
        return table

    def _sorted_table(self) -> pa.Table:
        """Every row the filter passes, sorted by the orderings (each key with its own direction and
        null placement, as DataFusion's sort in Lance), then offset and limit."""
        import pyarrow.compute as pc

        args = dict(self._unsorted)
        names = None if args["columns"] is None else _normalize_columns(args["columns"])
        extra = []
        if names is not None:
            extra = [o.column_name for o in self._order_by if o.column_name not in names]
            args["columns"] = names + [c for c in dict.fromkeys(extra)]
        table = LanceScanner(self._ds, **args).to_table()
        order = pa.array(np.arange(table.num_rows, dtype=np.int64))
        for o in reversed(self._order_by):  # stable passes, least significant key first
            column = _total_order_key(table.column(o.column_name).take(order))
            keys = pc.array_sort_indices(column, order="ascending" if o.ascending else "descending",
                                         null_placement="at_start" if o.nulls_first else "at_end")
            order = order.take(keys)
        table = table.take(order)
        if self._offset or self._limit is not None:
            table = table.slice(self._offset, self._limit)
        return table.drop_columns(list(dict.fromkeys(extra))) if extra else table

    _scan_open = False  # True while a to_table() that reports to scan_stats_callback runs (nested reads do not)

    def to_table(self) -> pa.Table:
        callback = self._args.get("scan_stats_callback")
        if callback is None or self._scan_open:
            return self._scan_table()
        self._scan_open = True
        before = _scan_counters()
        try:
            table = self._scan_table()
        finally:
            self._scan_open = False
        callback(_scan_statistics(before, _scan_counters()))
        return table

    def _scan_table(self) -> pa.Table:
        table = self._to_table()
        if self._expressions is not None:
            flagged = [n for option, n in (("with_row_id", "_rowid"), ("with_row_address", "_rowaddr"))
                       if self._args.get(option)]
            table = _evaluate_projection(table, self._expressions, flagged)
        return _json_out(table)

    def to_pandas(self, *, blob_mode: str = "lazy", **kwargs):
        """The scan as a pandas DataFrame. Blob columns come back as ``blob_mode`` asks: "lazy", a
        :class:`BlobFile` per row; "bytes", the bytes; "descriptions", as ``to_table`` gives them.
        Mirrors ``lance.LanceScanner.to_pandas``."""
        if blob_mode not in ("lazy", "bytes", "descriptions"):
            raise ValueError("blob_mode must be one of: 'lazy', 'bytes', 'descriptions'")
        table = self.to_table()
        blobs = [f.name for f in table.schema if _is_blob_field(f)]
        if not blobs or blob_mode == "descriptions":
            return table.to_pandas(**kwargs)
        if blob_mode == "bytes":
            return LanceScanner(self._ds, **{**self._args, "blob_handling": "all_binary", "scan_stats_callback": None}).to_table().to_pandas(**kwargs)
        from .blob import BlobFile

        requested = bool(self._args.get("with_row_address"))
        table = LanceScanner(self._ds, **{**self._args, "with_row_address": True, "scan_stats_callback": None}).to_table()
        addresses = table.column("_rowaddr").to_pylist()
        files = {}
        for name in blobs:
            rows = self._ds._take(addresses, [name], addresses=True, with_row_address=False,
                                  blob_handling=_nanolance.BLOB_LOCATIONS).column(name).to_pylist()
            files[name] = [None if r is None else
                           BlobFile(r["file"], r["kind"] == 3, 0 if r["kind"] == 2 else r["position"], r["size"])
                           for r in rows]
        drop = blobs + ([] if requested else ["_rowaddr"])
        rest = table.drop_columns(drop)
        import pandas as pd

        frame = rest.to_pandas(**kwargs) if rest.num_columns else pd.DataFrame(index=range(table.num_rows))
        for name in blobs:
            frame.insert(table.schema.get_field_index(name), name, pd.Series(files[name], dtype=object))
        return frame

    def _to_table(self) -> pa.Table:
        if self._search_filter_error is not None:
            raise self._search_filter_error
        if self._order_by:
            return self._sorted_table()
        if self._nearest is not None:
            return self._nearest_table()
        if self._fts is not None:
            return self._fts_table()
        if self._post_filter is not None:
            return self._shape(self._row_id_filtered())
        return self._shape(pa.table(self._read(stream=False)))

    def _row_id_filtered(self) -> pa.Table:
        """The scan with a filter on _rowid / _rowaddr: every row with its address (and the columns
        the filter reads), the filter evaluated by the scan's own expression engine, then offset and
        limit."""
        import re

        sql = self._post_filter
        stable = self._ds.has_stable_row_ids
        names = self._names
        extra = []
        if names is not None:
            extra = [n for n in self._ds._data_schema.names
                     if n not in names and re.search(r"(?<![A-Za-z0-9_])" + re.escape(n) + r"(?![A-Za-z0-9_])", sql)]
            if not names and not (self._with_row_id or self._with_row_address):
                self._drop_rowaddr = True
        note_data_files(self._ds)
        with native():
            table = pa.table(_nanolance._ds_scan(self._ds.uri, self._ds.version,
                                                 None if names is None else names + extra, self._fragment_ids, 0, -1,
                                                 stable, True, False, None, self._blob_handling,
                                                 self._use_scalar_index, **self._mask))
        address = table.column("_rowaddr")
        # without stable row ids, a row's id is its address
        probe = table if stable else table.append_column("_rowid", address)
        masks = []
        for batch in probe.combine_chunks().to_batches():
            with native():
                masks.append(np.frombuffer(_nanolance._filter_mask(batch, sql), dtype=np.uint8).astype(bool))
        mask = np.concatenate(masks) if masks else np.zeros(0, dtype=bool)
        table = table.filter(pa.array(mask, pa.bool_()))
        if self._offset or self._limit is not None:
            table = table.slice(self._offset, self._limit)
        if self._with_row_id and not stable:
            table = table.append_column("_rowid", table.column("_rowaddr"))
        drop = extra + ([] if self._with_row_address else ["_rowaddr"])
        if stable and not self._with_row_id:
            drop.append("_rowid")
        return table.drop_columns([c for c in drop if c in table.column_names])

    def _search(self, n):
        with native():
            ids, distances, plan, hits, misses = _nanolance._ds_nearest(
                self._ds.uri, self._ds.version, n["column"], n["q"], n["vectors"], n["k"], n["minimum_nprobes"],
                n["maximum_nprobes"], n["refine_factor"], n["metric"], n["use_index"], n["lower_bound"],
                n["upper_bound"], self._filter, self._prefilter, self._fast_search, n.get("ef"),
                self._ds._index_cache_enabled(), self._index_segments, self._mask["row_addr_allowlist"],
                self._mask["row_addr_blocklist"], n.get("approx_mode"))
        self._ds._count_index_cache(hits, misses)
        note_indexes(self._ds, column=n["column"])
        return ids, distances, plan

    def _nearest_one(self, n) -> pa.Table:
        """One query's k nearest rows: the columns asked for, then ``_distance`` (then the row id columns)."""
        ids, distances, _ = self._search(n)
        names = self._names
        if self._order is not None and "_distance" in self._order:
            names = [c for c in names if c != "_distance"] if names is not None else None
        early = self._rowid_before_distance()
        table = self._ds._take(list(ids), names, addresses=True, with_row_id=self._with_row_id or early,
                               with_row_address=self._with_row_address, blob_handling=self._blob_handling)
        system = [c for c in ("_rowid", "_rowaddr") if c in table.column_names]
        data = table.drop_columns(system)
        out = data
        if early and "_rowid" in system:
            out = out.append_column("_rowid", table.column("_rowid"))
        out = out.append_column("_distance", pa.array(distances, pa.float32()))
        for c in system:
            if c not in out.column_names:
                out = out.append_column(c, table.column(c))
        return out

    def _rowid_before_distance(self) -> bool:
        """fast_search returns `_rowid` without it being asked for, before `_distance` (pylance 12); with
        with_row_id it is one of the row id columns that come last. pylance 15 adds no `_rowid` of its own."""
        return bool(self._fast_search) and not self._asked_row_id and _nanolance.get_compat() != "lance15"

    def _nearest_table(self) -> pa.Table:
        """The k nearest rows. A batch (``self._nearest`` a list) runs each query in turn, its rows in query
        order with a leading ``query_index``; offset and limit then apply to the whole result."""
        batch = isinstance(self._nearest, list)
        matching = None
        if self._search_filter is not None:
            matching = self._search_filter_rows()
            if self._prefilter:
                if self._mask["row_addr_allowlist"] is not None:
                    raise unsupported("a full-text query filter with a row-address allowlist")
                self._mask["row_addr_allowlist"] = serialize_row_addrs(matching.tolist())
                self._masked = True
                matching = None
        tables = [self._nearest_one(n) for n in (self._nearest if batch else [self._nearest])]
        if matching is not None:  # the k nearest, kept where the query matches
            import pyarrow.compute as pc

            kept = []
            for t in tables:
                t = t.filter(pc.is_in(t["_rowaddr"], value_set=pa.array(matching, pa.uint64())))
                kept.append(t if self._asked_row_address else t.drop_columns(["_rowaddr"]))
            tables = kept
        out = tables[0] if len(tables) == 1 else pa.concat_tables(tables)
        if batch:
            index = np.repeat(np.arange(len(tables), dtype=np.int32), [t.num_rows for t in tables])
            out = out.add_column(0, pa.field("query_index", pa.int32(), nullable=False), pa.array(index, pa.int32()))
        if self._offset or self._limit is not None:
            out = out.slice(self._offset, self._limit)
        system = [c for c in ("_rowid", "_rowaddr") if c in out.column_names]
        if self._order is not None:
            # Named columns where named; `_distance`, when not named, after them; the row id columns last,
            # `_rowid` then `_rowaddr`, wherever they were named (as Lance 12 orders them).
            # The row id columns asked for with with_row_id / with_row_address go last; named ones stay where
            # they are named; fast_search's `_rowid` (not asked for) goes before `_distance`.
            explicit = [c for c in system if (self._asked_row_id if c == "_rowid" else self._asked_row_address)]
            order = [c for c in self._order if c in out.column_names and c not in explicit]
            order += [c for c in system if c not in explicit and c not in order]
            if "_distance" not in order and not self._no_score_autoprojection:
                order.append("_distance")
            order += [c for c in system if c not in order]
            if batch:
                order.insert(0, "query_index")
            out = out.select(order)
        elif self._no_score_autoprojection:
            out = out.drop_columns(["_distance"])
        meta = self._ds._info["schema_metadata"]
        if meta and out.schema.metadata != meta:
            out = out.replace_schema_metadata(meta)
        return out

    def _search_filter_rows(self) -> np.ndarray:
        """The row addresses the full-text query filter matches (every match, unranked)."""
        found = self._ds.scanner(full_text_query=self._search_filter, columns=[], with_row_address=True,
                                 fragments=None if self._fragment_ids is None else
                                 [self._ds.get_fragment(i) for i in self._fragment_ids]).to_table()
        return found["_rowaddr"].to_numpy().astype(np.uint64)

    def _fts_search(self):
        limit = None if self._limit is None else self._offset + self._limit
        with native():
            found = _nanolance._ds_full_text_search(self._ds.uri, self._ds.version, self._fts, limit, self._filter,
                                                    self._prefilter, self._fast_search,
                                                    self._mask["row_addr_allowlist"], self._mask["row_addr_blocklist"])
        note_indexes(self._ds, kind="inverted")
        return found

    def _fts_table(self) -> pa.Table:
        """The matching rows, best first: the columns asked for, then ``_score`` (then the row id columns)."""
        ids, scores, _, doc_indices = self._fts_search()
        names = self._names
        if self._order is not None and "_score" in self._order:
            names = [c for c in names if c != "_score"] if names is not None else None
        table = self._ds._take(list(ids), names, addresses=True, with_row_id=self._with_row_id,
                               with_row_address=self._with_row_address, blob_handling=self._blob_handling)
        system = [c for c in ("_rowid", "_rowaddr") if c in table.column_names]
        data = table.drop_columns(system)
        out = data.append_column("_score", pa.array(scores, pa.float32()))
        if doc_indices is not None:  # list-element documents: the element's position in its list
            out = out.append_column("_doc_index", pa.array([[d] for d in doc_indices], pa.list_(pa.uint32())))
        for c in system:
            out = out.append_column(c, table.column(c))
        if self._offset:
            out = out.slice(self._offset)
        if self._order is not None:
            order = [c for c in self._order if c in out.column_names]
            if "_score" not in order and not self._no_score_autoprojection:
                order.append("_score")
            order += [c for c in system if c not in order]
            out = out.select(order)
        elif self._no_score_autoprojection:
            out = out.drop_columns(["_score"])
        meta = self._ds._info["schema_metadata"]
        if meta and out.schema.metadata != meta:
            out = out.replace_schema_metadata(meta)
        return out

    def to_reader(self) -> pa.RecordBatchReader:
        streamed = self._streamed()
        if streamed is not None:
            return streamed
        table = self.to_table()
        return pa.RecordBatchReader.from_batches(table.schema, self._rebatch(table))

    def _streamable(self) -> bool:
        """A plain scan: read as a stream, batch by batch, not whole. What needs the whole result first (an
        ordering, a search, a row-id filter, computed columns, row offsets or versions, a byte-sized batch,
        late columns, statistics) is read whole."""
        return (self._search_filter_error is None and not self._order_by and self._nearest is None
                and self._fts is None and self._post_filter is None and self._expressions is None
                and not self._include_deleted and not self._row_offset and not self._row_versions
                and self._batch_size_bytes is None and self._args.get("scan_stats_callback") is None
                and not (self._names is not None and not self._names
                         and not (self._with_row_id or self._with_row_address))
                and not self._late_columns())

    def _streamed(self) -> Optional[pa.RecordBatchReader]:
        """The scan as a reader that decodes as it is read (None when the scan must be read whole): memory
        stays about one batch, not the result."""
        if not self._streamable():
            return None
        source = pa.RecordBatchReader.from_stream(self._read(stream=True))
        size = self._batch_size or os.environ.get("LANCE_DEFAULT_BATCH_SIZE")

        def shaped(batch):
            return _json_out(self._shape(pa.Table.from_batches([batch], schema=source.schema))).to_batches(
                max_chunksize=int(size) if size else None)

        first = []
        for batch in source:  # the first batch gives the shaped schema; an empty scan is read whole (cheaply)
            first = shaped(batch)
            if first:
                break
        if not first:
            table = self.to_table()
            return pa.RecordBatchReader.from_batches(table.schema, iter(table.to_batches()))

        def rest():
            yield from first
            for batch in source:
                yield from shaped(batch)

        return pa.RecordBatchReader.from_batches(first[0].schema, rest())

    def _rebatch(self, table: pa.Table, strict: bool = False) -> Iterator[pa.RecordBatch]:
        size = self._batch_size or os.environ.get("LANCE_DEFAULT_BATCH_SIZE")
        if not size and self._batch_size_bytes and table.num_rows:
            # About that many bytes a batch, by the rows' average in-memory size.
            size = max(1, self._batch_size_bytes * table.num_rows // max(table.nbytes, 1))
        if size and strict:  # batches of exactly `size` rows: one chunk per column, so no batch stops at one
            return iter(table.combine_chunks().to_batches(max_chunksize=int(size)))
        if size:
            return iter(table.to_batches(max_chunksize=int(size)))
        return iter(table.to_batches())

    def to_batches(self) -> Iterator[pa.RecordBatch]:
        streamed = self._streamed()
        if streamed is not None:
            return iter(streamed)
        return self._rebatch(self.to_table())

    def _count_from_index(self):
        """Count pushdown: the count of the filter from the scalar indices, when they answer it exactly.
        Returns (indexed, uncovered, lines, scanned): the rows the covered fragments' indices count, the
        fragments they do not cover and their scanned count, and the index lines. None when the indices
        do not answer exactly (the caller scans)."""
        if (self._filter is None or self._post_filter is not None or self._nearest is not None
                or self._limit is not None or self._offset or self._fragment_ids is not None
                or not self._use_scalar_index):
            return None
        # The answer is a function of the version and the filter (a version never changes), so this
        # dataset object keeps it: a repeat count reads no index or deletion file. Keyed by version
        # too -- delete() / insert() move this same object to a new version -- and bounded.
        memo = self._ds.__dict__.setdefault("_count_from_index_memo", {})
        key = (self._ds.version, self._filter)
        if key not in memo:
            if len(memo) >= 64:
                memo.clear()
            with native():
                memo[key] = _nanolance._ds_count_from_index(self._ds.uri, self._ds.version, self._filter)
        exact, indexed, uncovered, lines = memo[key]
        if not exact:
            return None
        scanned = 0
        if uncovered:
            scanned = LanceScanner(self._ds, columns=[], filter=self._filter, fragments=uncovered,
                                   with_row_address=True, use_scalar_index=False).to_table().num_rows
        return indexed, uncovered, lines, scanned

    def count_rows(self) -> int:
        if self._fts is not None:
            return len(self._fts_search()[0][self._offset:])
        self._restrict_to_indexed_fragments()
        counted = self._count_from_index()
        if counted is not None:
            return counted[0] + counted[3]
        if self._names is None and not (self._with_row_id or self._with_row_address):
            # Count by reading only what the filter needs (a row address column when it needs nothing).
            counter = LanceScanner(self._ds, columns=[], filter=self._post_filter or self._filter, limit=self._limit,
                                   offset=self._offset,
                                   fragments=self._fragment_ids, with_row_address=True,
                                   use_scalar_index=self._use_scalar_index)
            return counter.to_table().num_rows
        return self.to_table().num_rows

    # pyarrow.dataset.Scanner's other methods, overridden (see LanceDataset).
    @staticmethod
    def from_dataset(*args, **kwargs):
        raise NotImplementedError("from dataset")

    @staticmethod
    def from_fragment(*args, **kwargs):
        raise NotImplementedError("from fragment")

    @staticmethod
    def from_batches(*args, **kwargs):
        raise NotImplementedError("from batches")

    def scan_batches(self):
        return list(self.to_reader())

    def take(self, indices):
        raise NotImplementedError("take")

    def head(self, num_rows):
        return self.to_table()[:num_rows]

    @property
    def projected_schema(self) -> pa.Schema:
        return self.to_table().schema if self._names is not None else self._ds.schema

    @property
    def dataset_schema(self) -> pa.Schema:
        return self._ds.schema

    def explain_plan(self, verbose: bool = False) -> str:
        return self._explain(None)

    def _read_lines(self, read_metrics) -> List[str]:
        """The read of a filtered scan: eager columns in one read; late ones (late_materialization) by
        row address after the filter. ``read_metrics`` (from analyze_plan) goes on the first line."""
        names = self._scan_names()
        late = self._late_columns()
        tail = f", metrics=[{', '.join(read_metrics)}]" if read_metrics else ""
        if not late:
            # The read takes the filter's columns too (Lance's LanceRead lists them, even under columns=[]).
            names = names + [n for n in self._filter_columns() if n not in names]
            return [f"  LanceRead: projection=[{', '.join(names)}]{tail}"]
        eager = [n for n in names if n not in late]
        return [f"  LanceRead: projection=[{', '.join(eager)}]{tail}",
                f"  LanceRead: projection=[{', '.join(late)}], source=stream(_rowaddr)"]

    def _explain(self, read_metrics) -> str:
        lines = [f"nanolance scan of {self._ds.uri} v{self._ds.version}"]
        if self._nearest is not None:
            first = self._nearest[0] if isinstance(self._nearest, list) else self._nearest
            if isinstance(self._nearest, list):
                lines.append(f"  batch of {len(self._nearest)} queries: each runs as a single query, rows concatenated")
            lines += ["  " + line for line in self._search(first)[2]]
            return "\n".join(lines)
        if self._fts is not None:
            lines += ["  " + line for line in self._fts_search()[2]]
            return "\n".join(lines)
        if self._filter is not None:
            lines.append(f"  filter={self._filter}")
            lines += self._read_lines(read_metrics)
            if self._use_scalar_index:
                with native():
                    lines += ["  " + line for line in _nanolance._ds_explain_filter(
                        self._ds.uri, self._ds.version, self._filter)]
        return "\n".join(lines)

    def analyze_plan(self, *, count_rows: bool = False) -> str:
        """The plan, after running the scan. A filtered scan without a scalar index reads every row of
        its fragments (the filter is evaluated over them), so rows_scanned is their physical row count;
        with an index the scan reads only what the index returns and rows_scanned is not reported.
        ``count_rows=True``: the plan of the count (``count_rows()``), which an exact scalar index can
        answer from its mask (CountFromMask) for the fragments it covers."""
        if count_rows:
            return self._count_plan()
        plan = self.explain_plan()
        if self._filter is None or self._nearest is not None or self._fts is not None:
            return plan
        rows = self.to_table().num_rows
        metrics = [f"output_rows={rows}"]
        if "ScalarIndexQuery" not in plan and self._limit is None and not self._offset:
            frags = [f for f in self._ds.get_fragments()
                     if self._fragment_ids is None or f.fragment_id in self._fragment_ids]
            metrics += [f"rows_scanned={sum(f.physical_rows for f in frags)}", f"fragments_scanned={len(frags)}"]
        return self._explain(metrics)

    def _count_plan(self) -> str:
        counted = self._count_from_index()
        if counted is None:
            return self.analyze_plan()
        indexed, uncovered, lines, scanned = counted
        body = [f"CountFromMask: output_rows={indexed}"] + [f"  {line}" for line in lines]
        if uncovered:
            # The fragments no index covers are scanned, and their count added to the masked one.
            scan = [f"AggregateExec: mode=Partial, aggr=[count(*)], output_rows={scanned}",
                    f"  LanceRead: projection=[], fragments={uncovered}, filter={self._filter}"]
            body = ["UnionExec"] + ["  " + line for line in body + scan]
        final = ["AggregateExec: mode=Final, aggr=[count(*)], output_rows=1"] + ["  " + line for line in body]
        return "\n".join([f"nanolance count of {self._ds.uri} v{self._ds.version}"]
                         + ["  " + line for line in final])


class ScannerBuilder:
    """Mirrors ``lance.dataset.ScannerBuilder``: the scanner, configured one call at a time."""

    def __init__(self, ds: LanceDataset):
        self._ds = ds
        self._options: Dict[str, Any] = {}

    def _set(self, **kw) -> "ScannerBuilder":
        self._options.update(kw)
        return self

    def columns(self, cols=None) -> "ScannerBuilder":
        return self._set(columns=cols)

    def filter(self, filter) -> "ScannerBuilder":
        return self._set(filter=filter)

    def limit(self, n=None) -> "ScannerBuilder":
        return self._set(limit=n)

    def offset(self, n=None) -> "ScannerBuilder":
        return self._set(offset=n)

    def batch_size(self, batch_size: int) -> "ScannerBuilder":
        return self._set(batch_size=batch_size)

    def row_addr_prefilter(self, allowlist=None, blocklist=None) -> "ScannerBuilder":
        """Restrict the scan to the row addresses in `allowlist` and not in `blocklist` (serialize_row_addrs bytes)."""
        return self._set(row_addr_allowlist=allowlist, row_addr_blocklist=blocklist)

    def with_row_id(self, enabled: bool = True) -> "ScannerBuilder":
        return self._set(with_row_id=enabled)

    def with_row_address(self, enabled: bool = True) -> "ScannerBuilder":
        return self._set(with_row_address=enabled)

    def with_fragments(self, fragments) -> "ScannerBuilder":
        return self._set(fragments=fragments)

    def nearest(self, column, q, k=None, metric=None, nprobes=None, minimum_nprobes=None, maximum_nprobes=None,
                refine_factor=None, use_index=True, ef=None, distance_range=None, **kwargs) -> "ScannerBuilder":
        return self._set(nearest=dict(column=column, q=q, k=k, metric=metric, nprobes=nprobes,
                                      minimum_nprobes=minimum_nprobes, maximum_nprobes=maximum_nprobes,
                                      refine_factor=refine_factor, use_index=use_index, ef=ef,
                                      distance_range=distance_range, **kwargs))

    def full_text_search(self, query, columns=None) -> "ScannerBuilder":
        if hasattr(query, "inner"):
            return self._set(full_text_query=query)
        return self._set(full_text_query={"query": query, "columns": columns})

    def prefilter(self, enabled: bool) -> "ScannerBuilder":
        return self._set(prefilter=enabled)

    def fast_search(self, enabled: bool) -> "ScannerBuilder":
        return self._set(fast_search=enabled)

    def __getattr__(self, name):
        # Tuning knobs with no effect on the result (readahead, io buffers, ...).
        if name.startswith("_"):
            raise AttributeError(name)
        return lambda *args, **kwargs: self

    def to_scanner(self) -> LanceScanner:
        return LanceScanner(self._ds, **self._options)


# ── writes ────────────────────────────────────────────────────────────────────────────────────────


# ── JSON columns ───────────────────────────────────────────────────────────────────────────────────
# Lance stores JSON as JSONB in a large_binary column marked lance.json and reads it back as
# arrow.json text (pa.json_()); nanolance does the same, converting at the edges (jsonb.hpp).

_LANCE_JSON = {b"ARROW:extension:name": b"lance.json", b"ARROW:extension:metadata": b""}


def _is_arrow_json(field: pa.Field) -> bool:
    t = field.type
    return isinstance(t, pa.BaseExtensionType) and t.extension_name == "arrow.json"


def _is_lance_json(field: pa.Field) -> bool:
    return pa.types.is_large_binary(field.type) and (field.metadata or {}).get(b"ARROW:extension:name") == b"lance.json"


def _json_in_schema(schema: pa.Schema) -> pa.Schema:
    return pa.schema([pa.field(f.name, pa.large_binary(), f.nullable, {**(f.metadata or {}), **_LANCE_JSON})
                      if _is_arrow_json(f) else f for f in schema], metadata=schema.metadata)


def _json_in(batch: pa.RecordBatch) -> pa.RecordBatch:
    """arrow.json text columns as JSONB (Lance's errors for text that is not JSON)."""
    columns = []
    for field, column in zip(batch.schema, batch.columns):
        if _is_arrow_json(field):
            try:
                column = pa.Array._import_from_c_capsule(*_nanolance._json_encode(column.storage))
            except ValueError as exc:
                raise OSError(f"LanceError(Arrow): Invalid argument error: {exc}") from None
        columns.append(column)
    return pa.RecordBatch.from_arrays(columns, schema=_json_in_schema(batch.schema))


def _json_out_field(field: pa.Field) -> pa.Field:
    meta = {k: v for k, v in (field.metadata or {}).items()
            if k not in (b"ARROW:extension:name", b"ARROW:extension:metadata")}
    return pa.field(field.name, pa.json_(pa.utf8()), field.nullable, meta or None)


def _json_out_schema(schema: pa.Schema) -> pa.Schema:
    if not any(_is_lance_json(f) for f in schema):
        return schema
    return pa.schema([_json_out_field(f) if _is_lance_json(f) else f for f in schema], metadata=schema.metadata)


def _json_out(table: pa.Table) -> pa.Table:
    """lance.json JSONB columns as arrow.json text, as pylance returns them."""
    if not any(_is_lance_json(f) for f in table.schema):
        return table
    columns = []
    for field, column in zip(table.schema, table.columns):
        if _is_lance_json(field):
            chunks = [pa.ExtensionArray.from_storage(
                pa.json_(pa.utf8()), pa.Array._import_from_c_capsule(*_nanolance._json_decode(c)))
                for c in column.chunks]
            column = pa.chunked_array(chunks, type=pa.json_(pa.utf8()))
        columns.append(column)
    return pa.Table.from_arrays(columns, schema=_json_out_schema(table.schema))


_ARROW_DISPLAY = {"int8": "Int8", "int16": "Int16", "int32": "Int32", "int64": "Int64", "uint8": "UInt8",
                  "uint16": "UInt16", "uint32": "UInt32", "uint64": "UInt64", "halffloat": "Float16",
                  "float": "Float32", "double": "Float64", "string": "Utf8", "large_string": "LargeUtf8",
                  "bool": "Boolean", "binary": "Binary", "large_binary": "LargeBinary"}


def _arrow_display(tp: pa.DataType) -> str:
    """An Arrow type as pylance's errors name it (Int64, Float32, Utf8, ...)."""
    return _ARROW_DISPLAY.get(str(tp), str(tp))


def _cast_family(tp: pa.DataType) -> str:
    """The types a column may be cast between (pylance's alter_columns): within integers, within
    floats, within strings. Anything else is cast only to its own type."""
    if pa.types.is_integer(tp):
        return "integer"
    if pa.types.is_floating(tp):
        return "floating"
    if pa.types.is_string(tp) or pa.types.is_large_string(tp):
        return "string"
    return str(tp)


_DICT_I32 = pa.dictionary(pa.int32(), pa.utf8())
_DICT_I8 = pa.dictionary(pa.int8(), pa.utf8())


def _dictionary(values: List[str], index_type: pa.DataType) -> pa.DictionaryArray:
    """A dictionary-encoded string column of `values`, with indices of `index_type`."""
    uniques = list(dict.fromkeys(values))
    where = {v: i for i, v in enumerate(uniques)}
    return pa.DictionaryArray.from_arrays(pa.array([where[v] for v in values], index_type),
                                          pa.array(uniques, pa.utf8()))


def _coerce_reader(data_obj: ReaderLike, schema: Optional[pa.Schema] = None) -> pa.RecordBatchReader:
    """Any of the inputs pylance's write_dataset takes, as a RecordBatchReader, with JSON columns
    (arrow.json) as the JSONB Lance stores (lance.json)."""
    reader = _coerce_reader_raw(data_obj, schema)
    if not any(_is_arrow_json(f) for f in reader.schema):
        return reader
    target = _json_in_schema(reader.schema)
    return pa.RecordBatchReader.from_batches(target, (_json_in(b) for b in reader))


def _coerce_reader_raw(data_obj: ReaderLike, schema: Optional[pa.Schema] = None) -> pa.RecordBatchReader:
    """Any of the inputs pylance's write_dataset takes, as a RecordBatchReader.

    Follows pylance's ``lance.types._coerce_reader`` (Apache-2.0, The Lance Authors).
    """
    if type(data_obj).__module__.startswith("pandas") and type(data_obj).__name__ == "DataFrame":
        return pa.Table.from_pandas(data_obj, schema=schema).to_reader()
    if isinstance(data_obj, pa.Table):
        return (data_obj if schema is None else data_obj.cast(schema)).to_reader()
    if isinstance(data_obj, pa.RecordBatch):
        table = pa.Table.from_batches([data_obj])
        return (table if schema is None else table.cast(schema)).to_reader()
    if isinstance(data_obj, LanceDataset):
        return data_obj.scanner().to_reader()
    if isinstance(data_obj, LanceScanner):
        return data_obj.to_reader()
    if isinstance(data_obj, pa.RecordBatchReader):
        return data_obj
    if type(data_obj).__module__.startswith("polars") and type(data_obj).__name__ == "DataFrame":
        return data_obj.to_arrow().to_reader()
    try:
        import pyarrow.dataset as pds

        if isinstance(data_obj, pds.Dataset):
            return pds.Scanner.from_dataset(data_obj).to_reader()
        if isinstance(data_obj, pds.Scanner):
            return data_obj.to_reader()
    except ImportError:  # pragma: no cover
        pass
    if isinstance(data_obj, dict):
        batch = pa.RecordBatch.from_pydict(data_obj, schema=schema)
        return pa.RecordBatchReader.from_batches(batch.schema, [batch])
    if isinstance(data_obj, list) and data_obj and isinstance(data_obj[0], dict):
        batch = pa.RecordBatch.from_pylist(data_obj, schema=schema)
        return pa.RecordBatchReader.from_batches(batch.schema, [batch])
    if isinstance(data_obj, list) and data_obj and _is_pydantic(data_obj[0]):
        from nanolance.lance.pydantic import _pydantic_reader

        return _pydantic_reader(data_obj, schema, type(data_obj[0]))
    if hasattr(data_obj, "__arrow_c_stream__"):
        return pa.RecordBatchReader.from_stream(data_obj, schema=schema)
    if isinstance(data_obj, Iterable):
        if schema is None:
            raise TypeError("a schema is required to write an iterable of batches")

        def cast_batches():
            for batch in data_obj:
                if isinstance(batch, pa.Table):
                    for b in batch.to_batches():
                        yield b.cast(schema) if b.schema != schema else b
                elif isinstance(batch, pa.RecordBatch):
                    yield batch.cast(schema) if batch.schema != schema else batch
                else:
                    raise TypeError(f"expected RecordBatch, got {type(batch)}")

        return pa.RecordBatchReader.from_batches(schema, cast_batches())
    raise TypeError(f"Unknown data type {type(data_obj)}. Please check the documentation.")


def _is_pydantic(obj) -> bool:
    try:
        from pydantic import BaseModel
    except ImportError:
        return False
    return isinstance(obj, BaseModel)


_MODES = {"create": _nanolance.COMMIT_CREATE, "append": _nanolance.COMMIT_APPEND,
          "overwrite": _nanolance.COMMIT_OVERWRITE, "create_or_append": _nanolance.COMMIT_CREATE_OR_APPEND}


def write_dataset(
    data_obj: ReaderLike,
    uri: Optional[Union[str, Path, LanceDataset]] = None,
    schema: Optional[pa.Schema] = None,
    mode: str = "create",
    *,
    max_rows_per_file: int = 1024 * 1024,
    max_rows_per_group: int = 1024,
    max_bytes_per_file: int = 90 * 1024 * 1024 * 1024,
    commit_lock=None,
    progress=None,
    storage_options: Optional[Dict[str, str]] = None,
    data_storage_version: Optional[str] = None,
    use_legacy_format: Optional[bool] = None,
    enable_v2_manifest_paths: bool = True,
    enable_stable_row_ids: bool = False,
    auto_cleanup_options=None,
    commit_message: Optional[str] = None,
    transaction_properties: Optional[Dict[str, str]] = None,
    initial_bases=None,
    target_bases=None,
    target_all_bases: bool = False,
    namespace=None,
    table_id=None,
    external_blob_mode: str = "reference",
    allow_external_blob_outside_bases: bool = False,
    blob_pack_file_size_threshold: Optional[int] = None,
    **kwargs,
) -> LanceDataset:
    """Write data to a Lance dataset. Mirrors ``lance.write_dataset``: one new version per call.

    Blob v2 columns (``blob_field`` / ``blob_array``) are stored as Lance stores them: bytes inline,
    packed or dedicated by size, URIs as external references -- which, the dataset having no
    registered external bases, takes ``allow_external_blob_outside_bases=True``. With
    ``external_blob_mode="ingest"`` the bytes a URI names are copied into the dataset instead."""
    namespace_client = kwargs.pop("namespace_client", None)
    if namespace_client is None:
        namespace_client = namespace
    if uri is not None and (namespace_client is not None or table_id is not None):
        raise ValueError("Cannot specify both 'uri' and 'namespace_client/table_id'. "
                         "Please provide either 'uri' or both 'namespace_client' and 'table_id'.")
    if uri is None and namespace_client is None and table_id is None:
        raise ValueError("Must specify either 'uri' or both 'namespace_client' and 'table_id'.")
    if (namespace_client is None) != (table_id is None):
        raise ValueError("Both 'namespace_client' and 'table_id' must be provided together.")
    managed = False
    if namespace_client is not None:
        from lance_namespace import DeclareTableRequest, DescribeTableRequest

        if mode == "create":
            response = namespace_client.declare_table(DeclareTableRequest(id=table_id, location=None))
        elif mode in ("append", "overwrite"):
            response = namespace_client.describe_table(DescribeTableRequest(id=table_id, version=None))
        else:
            raise ValueError(f"Invalid mode: {mode}")
        uri = response.location
        if not uri:
            raise ValueError(f"Namespace did not return a table location in {mode} response")
        managed = getattr(response, "managed_versioning", None) is True
        before = LanceDataset(uri).version if _exists(_path_of(uri)) else 0
        ds = write_dataset(data_obj, uri, schema, mode, max_rows_per_file=max_rows_per_file,
                           max_rows_per_group=max_rows_per_group, max_bytes_per_file=max_bytes_per_file,
                           commit_lock=commit_lock, progress=progress, storage_options=storage_options,
                           data_storage_version=data_storage_version, use_legacy_format=use_legacy_format,
                           enable_v2_manifest_paths=enable_v2_manifest_paths,
                           enable_stable_row_ids=enable_stable_row_ids, auto_cleanup_options=auto_cleanup_options,
                           commit_message=commit_message, transaction_properties=transaction_properties,
                           initial_bases=initial_bases, target_bases=target_bases,
                           target_all_bases=target_all_bases,
                           external_blob_mode=external_blob_mode,
                           allow_external_blob_outside_bases=allow_external_blob_outside_bases,
                           blob_pack_file_size_threshold=blob_pack_file_size_threshold, **kwargs)
        ds._attach_namespace(namespace_client, table_id, managed)
        if managed:
            _report_versions(ds, before)
        return ds
    if mode not in ("create", "append", "overwrite"):  # pylance's modes; create-or-append is how append starts one
        raise ValueError(f"Invalid mode: {mode}; expected one of create, append, overwrite")
    if data_storage_version not in (None, "stable", "2.2", "next") or use_legacy_format:
        raise unsupported(f"data_storage_version={data_storage_version!r} (nanolance writes 2.2)")
    if max_rows_per_file is not None and int(max_rows_per_file) <= 0:
        raise ValueError("max_rows_per_file must be greater than 0")
    if external_blob_mode not in ("reference", "ingest"):
        raise ValueError(f"Invalid user input: Invalid external blob mode: {external_blob_mode}")
    if external_blob_mode == "ingest" and allow_external_blob_outside_bases:
        raise OSError('Invalid user input: allow_external_blob_outside_bases only applies when '
                      'external_blob_mode="reference"')
    if blob_pack_file_size_threshold is not None:
        from .blob import _validate_threshold

        _validate_threshold("blob_pack_file_size_threshold", blob_pack_file_size_threshold, allow_zero=False)
    path = _path_of(uri)
    if path.startswith("s3://"):
        # The bucket's credentials and endpoint (pylance's storage_options keys), for the writes and for
        # the dataset returned.
        with native():
            _nanolance._set_storage_options(path, {str(k): str(v) for k, v in (storage_options or {}).items()})
        if initial_bases or target_bases or target_all_bases:
            raise unsupported("base paths on object stores")
    reader = _coerce_reader(data_obj, schema)
    for key, value in (reader.schema.metadata or {}).items():
        try:
            value.decode("utf-8")
        except UnicodeDecodeError:
            raise ValueError(f"Metadata key {key!r} is not valid utf8. "
                             "Consider base64 encode for generic binary metadata.") from None
    exists = _exists(path)
    in_memory = not isinstance(uri, LanceDataset) and os.fspath(uri).startswith("memory://")
    if mode == "create" and exists and in_memory:
        # Every memory:// write is its own store in Lance: creating one never finds an earlier one.
        import shutil

        shutil.rmtree(path, ignore_errors=True)
        exists = False
    if mode == "create" and exists:
        raise OSError(f"Dataset already exists: {path}")
    targets = _base_plan(uri, path, exists, mode, initial_bases, target_bases, target_all_bases)

    def setup(writer, exists: bool) -> None:
        if auto_cleanup_options is not None and not exists:
            # Recorded in the first version's config, as Lance records it when it creates a dataset.
            with native():
                writer.set_initial_config("lance.auto_cleanup.interval", str(int(auto_cleanup_options["interval"])))
                writer.set_initial_config("lance.auto_cleanup.older_than",
                                          _format_duration(int(auto_cleanup_options["older_than_seconds"])))
        properties = dict(transaction_properties or {})
        if commit_message is not None:
            properties[LANCE_COMMIT_MESSAGE_KEY] = str(commit_message)
        for key, value in properties.items():
            with native():
                writer.set_transaction_property(str(key), str(value))
        if blob_pack_file_size_threshold is not None:
            writer.set_blob_pack_file_size(int(blob_pack_file_size_threshold))
        if enable_stable_row_ids:
            with native():
                writer.set_stable_row_ids(True)
        _set_base_plan(writer, initial_bases, targets, exists)

    append = mode == "append" and exists
    # An append to a dataset that does not exist yet creates it, as pylance's does -- as a create-or-append, so
    # that of many writers starting the dataset at once one creates it and the others append (it used to commit
    # as an overwrite, and a later starter replaced the earlier one's rows).
    code = _MODES["append" if append else ("create_or_append" if mode == "append" else mode)]
    shown = _display_uri(uri, path)
    if append:
        _warn_mixed_format(_latest_info(path), shown)
    log = _native_log.enabled(_native_log.DATASET_EVENTS) or _native_log.enabled(_native_log.FILE_AUDIT)
    if log:
        # Lance's log for a write: opened (or not, for a create), writing, data files, commit.
        before_version = 0
        if exists:
            with native():
                before_version = int(_nanolance._ds_info(path, None)["version"])
            _native_log.loading(shown, status="success", version=before_version)
        else:
            _native_log.loading(shown, status="error")
        _native_log.writing(shown, "Append" if append else ("Overwrite" if exists else "Create"))
        before_files = _native_log.data_files(path)
    with _native_log.quiet():
        writer, _ = _stage_write(path, reader, mode=mode, progress=progress, max_rows_per_file=max_rows_per_file,
                                 max_bytes_per_file=max_bytes_per_file, external_blob_mode=external_blob_mode,
                                 allow_external_blob_outside_bases=allow_external_blob_outside_bases, setup=setup)
    with native():
        writer.finish(code)
    if log:
        new_files = sorted(_native_log.data_files(path) - before_files)
        for name in new_files:
            _native_log.file_audit("create", "data", name)
        _native_log.debug("nanolance::dataset", f"write {shown}: {len(new_files)} data file(s) written")
        if not exists:
            _native_log.loading(shown, status="error")
        with native():
            after_version = int(_nanolance._ds_info(path, None)["version"])
        _native_log.new_versions(shown, path, before_version, after_version, "Append" if append else "Overwrite")
    with _native_log.quiet():
        return LanceDataset(path, storage_options=storage_options) if path.startswith("s3://") else LanceDataset(path)


def _base_plan(uri, path: str, exists: bool, mode: str, initial_bases, target_bases, target_all_bases,
               include_primary: bool = True):
    """The base paths a write sees, and where its new fragments go: (directory, base_id) pairs, or None
    for the dataset's own data. An existing dataset keeps its bases (an overwrite inherits them); a new
    one registers initial_bases."""
    bases: list = []
    if exists and (initial_bases or target_bases or target_all_bases):
        if initial_bases and mode == "append":
            raise OSError("Invalid user input: Cannot register new bases in Append mode. "
                          "Only CREATE mode can register new bases.")
        if initial_bases:
            raise unsupported("Overwrite with initial_bases (multiple base paths)")
        current = uri if isinstance(uri, LanceDataset) else LanceDataset(path)
        bases = list(current._info.get("base_paths", []))
    if not exists:
        bases = _new_base_dicts(initial_bases or [])
    return _fragment_targets(path, bases, target_bases, target_all_bases, include_primary) \
        if (target_bases or target_all_bases) else None


def _set_base_plan(writer, initial_bases, targets, exists: bool) -> None:
    """Hand a base plan to the writer: the bases a new dataset registers, and where its fragments go."""
    if initial_bases and not exists:
        with native():
            writer.set_initial_bases([base.path for base in initial_bases],
                                     [base.name for base in initial_bases],
                                     [int(bool(base.is_dataset_root)) for base in initial_bases])
    if targets is not None:
        with native():
            writer.set_fragment_targets([directory for directory, _ in targets],
                                        [int(base_id) for _, base_id in targets])


def _file_events(progress, fragment_id):
    """The writer's data-file events as a FragmentWriteProgress sees them (pylance's begin and complete): a
    file begins with its first rows, under the name it will have, and completes once written."""
    from nanolance.lance.fragment import DataFile, FragmentMetadata

    def events(event: int, name: str, rows: int) -> None:
        fragment = FragmentMetadata(id=0 if fragment_id is None else int(fragment_id),
                                    files=[DataFile(path=name, fields=[])],
                                    physical_rows=rows if event == 2 else None)
        if event == 0:
            progress.begin(fragment)
        else:
            progress.complete(fragment)

    return events


def _stage_write(path: str, reader: pa.RecordBatchReader, *, mode: str, max_rows_per_file: Optional[int],
                 max_bytes_per_file: Optional[int], external_blob_mode: str = "reference",
                 allow_external_blob_outside_bases: bool = False, setup=None, keep_empty: bool = True,
                 progress=None, fragment_id=None):
    """Write `reader`'s rows as staged data files under `path` (none published): appended to the
    dataset's schema with mode "append" on a dataset that exists, a new schema otherwise. Returns the
    writer -- for its finish() to commit the files or take() to hand them over -- and the rows written."""
    exists = _exists(path)
    append = mode == "append" and exists
    if _nanolance.get_compat() == "lance15" and not (append and LanceDataset(path).data_storage_version < "2.2"):
        reader = _promote_legacy_blobs(reader)  # a 2.0 or 2.1 dataset keeps its legacy blob columns
    blob_columns = [i for i, f in enumerate(reader.schema) if _is_blob_v2(f)]
    target = None
    if append:
        target = LanceDataset(path)._data_schema
        _check_append_schema(target, reader.schema, allow_subset=True)
        _check_blob_thresholds(target, reader.schema)
    options = _nanolance.WriteOptions()
    max_bytes = int(max_bytes_per_file or 0)
    with native():
        writer = _nanolance._StagedWriter(path, options, append, int(max_rows_per_file or 0),
                                          max_bytes if max_bytes < 2**62 else 0)
    if setup is not None:
        setup(writer, exists)
    if target is not None and len(reader.schema.names) < len(target.names):
        # Part of the schema: the new files hold those columns alone, as Lance writes them, and the
        # others read as null.
        target = pa.schema([f for f in target if f.name in reader.schema.names], metadata=target.metadata)
        with native():
            writer.project(target.names)
    if progress is not None:
        with native():
            writer.set_file_events(_file_events(progress, fragment_id))
    wrote = False
    rows = 0
    limit = int(max_rows_per_file or 0)
    in_file = 0
    for batch in reader:
        if blob_columns:
            batch = _blob_batch(batch, blob_columns, external_blob_mode, allow_external_blob_outside_bases)
        if target is not None:
            batch = _conform(batch, target)
        if batch.num_rows == 0 and (wrote or not keep_empty):
            continue
        rows += batch.num_rows
        # A file (fragment) ends at max_rows_per_file rows, wherever that falls in a batch.
        start = 0
        while True:
            take = batch.num_rows - start if not limit else min(batch.num_rows - start, limit - in_file)
            piece = batch.slice(start, take) if (start or take != batch.num_rows) else batch
            with native():
                writer.write_batch(piece)
            wrote = True
            in_file = (in_file + take) % limit if limit else 0
            start += take
            if start >= batch.num_rows:
                break
    if not wrote and keep_empty:
        empty_schema = target if target is not None else reader.schema
        with native():
            writer.write_batch(pa.RecordBatch.from_pylist([], schema=empty_schema))
    return writer, rows


def _is_blob_field(field: pa.Field) -> bool:
    """A blob column, as a scan returns it: a Blob v2 or a legacy blob column."""
    metadata = field.metadata or {}
    return metadata.get(b"lance-encoding:blob") == b"true" or _is_blob_v2(field)


_BLOB_KIND_EXTERNAL = 3  # a blob description's kind: 0 inline, 1 packed, 2 dedicated, 3 external


def _refuse_duplicate_join_keys(right: pa.Table, right_on: str) -> None:
    """Lance 15's merge (HashJoiner::try_new): a right-side key seen twice, null included, is refused, naming
    the batch and row of its second appearance."""
    seen = set()
    for batch_i, batch in enumerate(right.to_batches()):
        for row_i, key in enumerate(batch.column(right_on).to_pylist()):
            if key in seen:
                shown = "NULL" if key is None else key
                raise OSError(f"Invalid user input: Duplicate right-side join key in column '{right_on}': {shown} "
                              f"(batch {batch_i}, row {row_i}). Right-side join keys must be unique.")
            seen.add(key)


def _is_legacy_blob(field: pa.Field) -> bool:
    return (field.metadata or {}).get(b"lance-encoding:blob") == b"true" and not _is_blob_v2(field)


def _promoted_field(field: pa.Field) -> pa.Field:
    """`field` with every legacy blob column in it (at any depth) a Blob v2 column, as Lance 15's
    promote_legacy_blob_schema makes it: the blob marker dropped, the field's other metadata kept."""
    from nanolance.lance.blob import BlobType

    if _is_legacy_blob(field):
        metadata = {k: v for k, v in (field.metadata or {}).items() if k != b"lance-encoding:blob"}
        return pa.field(field.name, BlobType(), nullable=field.nullable, metadata=metadata)
    typ = field.type
    if pa.types.is_struct(typ):
        typ = pa.struct([_promoted_field(typ.field(i)) for i in range(typ.num_fields)])
    elif pa.types.is_list(typ) or pa.types.is_large_list(typ):
        item = _promoted_field(typ.value_field)
        typ = pa.list_(item) if pa.types.is_list(typ) else pa.large_list(item)
    return field if typ == field.type else pa.field(field.name, typ, nullable=field.nullable, metadata=field.metadata)


def _promoted_array(array: pa.Array, old: pa.Field, new: pa.Field) -> pa.Array:
    """`array` (of field `old`) as field `new` holds it: each legacy blob's bytes inline in a Blob v2 array."""
    if old.type == new.type and not _is_legacy_blob(old):
        return array
    mask = array.is_null() if array.null_count else None
    if _is_legacy_blob(old):
        storage_type = new.type.storage_type
        data = array.cast(pa.large_binary())
        children = [data] + [pa.nulls(len(array), storage_type.field(i).type) for i in range(1, storage_type.num_fields)]
        struct = pa.StructArray.from_arrays(children, fields=list(storage_type), mask=mask)
        return pa.ExtensionArray.from_storage(new.type, struct)
    if pa.types.is_struct(old.type):
        children = [_promoted_array(array.field(i), old.type.field(i), new.type.field(i))
                    for i in range(old.type.num_fields)]
        return pa.StructArray.from_arrays(children, fields=list(new.type), mask=mask)
    values = _promoted_array(array.values, old.type.value_field, new.type.value_field)
    kind = pa.ListArray if pa.types.is_list(old.type) else pa.LargeListArray
    return kind.from_arrays(array.offsets, values, type=new.type, mask=mask)


def _promote_legacy_blobs(reader: pa.RecordBatchReader) -> pa.RecordBatchReader:
    """Lance 15's write of a legacy blob input at file version 2.2: stored as Blob v2, bytes inline, with
    the default thresholds (lance-table-runtime write/schema.rs promote_legacy_blob_schema)."""
    old = reader.schema
    new = pa.schema([_promoted_field(f) for f in old], metadata=old.metadata)
    if new.equals(old, check_metadata=True):
        return reader

    def batches():
        for batch in reader:
            columns = [_promoted_array(batch.column(i), old.field(i), new.field(i)) for i in range(len(old))]
            yield pa.record_batch(columns, schema=new)

    return pa.RecordBatchReader.from_batches(new, batches())


def _is_blob_v2(field: pa.Field) -> bool:
    if getattr(field.type, "extension_name", None) == "lance.blob.v2":
        return True
    return (field.metadata or {}).get(b"ARROW:extension:name") == b"lance.blob.v2"


_URI_SCHEME = re.compile(r"^[A-Za-z][A-Za-z0-9+.-]*:")


def _blob_batch(batch: pa.RecordBatch, columns, mode: str, allow_outside: bool) -> pa.RecordBatch:
    """Lance's handling of a blob column's URIs before the write: in "reference" mode each must be
    allowed outside the dataset (there are no registered bases) and be absolute; in "ingest" mode the
    bytes each names are read and written as the blob's data."""
    import pyarrow.compute as pc

    arrays = list(batch.columns)
    for i in columns:
        column = arrays[i]
        storage = column.storage if isinstance(column, pa.ExtensionArray) else column
        names = [storage.type.field(k).name for k in range(storage.type.num_fields)]
        if "uri" not in names or "data" not in names:
            continue
        children = dict(zip(names, storage.flatten()))  # sliced, and null where the row is
        uri, data = children["uri"], children["data"]
        external = pc.and_(uri.is_valid(), data.is_null())
        if "size" in children and mode == "ingest":
            # A row Lance refuses (an empty or half-given range) stays as it is, for the writer to refuse.
            size, position = children["size"], children["position"]
            whole = pc.and_(size.is_null(), position.is_null())
            ranged = pc.and_(pc.and_(size.is_valid(), position.is_valid()), pc.greater(size, 0))
            external = pc.and_(external, pc.or_(whole, pc.fill_null(ranged, False)))
        if not pc.any(external).as_py():
            continue
        if mode == "reference":
            if not allow_outside:
                raise OSError(f"Invalid user input: External blob URI '{uri.filter(external)[0].as_py()}' is "
                              "outside registered external bases (dataset root is not allowed). Set "
                              "allow_external_blob_outside_bases=true to store it as absolute external URI.")
            relative = pc.and_(external, pc.invert(pc.match_substring_regex(uri, _URI_SCHEME.pattern)))
            if pc.any(relative).as_py():
                raise OSError(f"Invalid user input: External URI '{uri.filter(relative)[0].as_py()}' is outside "
                              "registered external bases and is not a valid absolute URI")
            continue
        uris = uri.to_pylist()
        positions = children["position"].to_pylist() if "position" in children else [None] * len(uris)
        sizes = children["size"].to_pylist() if "size" in children else [None] * len(uris)
        values = data.to_pylist()
        for r in pc.indices_nonzero(external).to_pylist():
            with native():
                if positions[r] is None:
                    size = _nanolance._external_blob_size(uris[r])
                    values[r] = _nanolance._blob_read(uris[r], True, 0, size, 0, size)
                else:
                    values[r] = _nanolance._blob_read(uris[r], True, positions[r], sizes[r], 0, sizes[r])
            uris[r] = positions[r] = sizes[r] = None
        rebuilt = {"data": pa.array(values, pa.large_binary()), "uri": pa.array(uris, pa.utf8()),
                   "position": pa.array(positions, pa.uint64()), "size": pa.array(sizes, pa.uint64())}
        struct = pa.StructArray.from_arrays([rebuilt[n] for n in names], fields=list(storage.type),
                                            mask=storage.is_null())
        arrays[i] = pa.ExtensionArray.from_storage(column.type, struct) if isinstance(column, pa.ExtensionArray) \
            else struct
    return pa.RecordBatch.from_arrays(arrays, schema=batch.schema)


def _holds_blob(typ: pa.DataType) -> bool:
    if getattr(typ, "extension_name", None) == "lance.blob.v2":
        return True
    if pa.types.is_struct(typ):
        return any(_holds_blob(f.type) for f in typ)
    if pa.types.is_list(typ) or pa.types.is_large_list(typ):
        return _holds_blob(typ.value_type)
    return False


def _retype(column: pa.Array, typ: pa.DataType) -> pa.Array:
    """`column` as `typ` where a cast cannot make it so: a struct or list holding blob columns, whose
    extension types pyarrow will not cast between (the same lance.blob.v2, another Python class)."""
    if getattr(typ, "extension_name", None) == "lance.blob.v2":
        return _blob_reshape(column, typ)
    if pa.types.is_struct(typ):
        children = column.flatten()  # sliced, a parent's nulls carried down
        names = [column.type.field(k).name for k in range(column.type.num_fields)]
        return pa.StructArray.from_arrays([_retype(children[names.index(f.name)], f.type) for f in typ],
                                          fields=list(typ), mask=column.is_null())
    if pa.types.is_list(typ) or pa.types.is_large_list(typ):
        return type(column).from_arrays(column.offsets, _retype(column.values, typ.value_type), type=typ,
                                        mask=column.is_null())
    return column if column.type == typ else column.cast(typ)


def _blob_reshape(column: pa.Array, typ: pa.DataType) -> pa.Array:
    """A blob column (or its storage) as `typ`, in either of Lance's logical shapes (struct<data, uri>
    and struct<data, uri, position, size>): the children it lacks are null."""
    storage = column.storage if isinstance(column, pa.ExtensionArray) else column
    target = typ.storage_type if isinstance(typ, pa.ExtensionType) else typ
    have = dict(zip([storage.type.field(k).name for k in range(storage.type.num_fields)], storage.flatten()))
    children = [have.get(f.name, pa.nulls(len(storage), f.type)) for f in target]
    struct = pa.StructArray.from_arrays(children, fields=list(target), mask=storage.is_null())
    return pa.ExtensionArray.from_storage(typ, struct) if isinstance(typ, pa.ExtensionType) else struct


_BLOB_THRESHOLDS = ((b"lance-encoding:blob-inline-size-threshold", 64 * 1024),
                    (b"lance-encoding:blob-dedicated-size-threshold", 4 * 1024 * 1024),
                    (b"lance-encoding:blob-pack-file-size-threshold", 1024 * 1024 * 1024))


def _check_blob_thresholds(target: pa.Schema, given: pa.Schema) -> None:
    """Lance's check on an append: a blob threshold the new data sets must be the dataset's."""
    for field in given:
        if field.name not in target.names:
            continue
        existing = target.field(field.name)
        if not (_is_blob_v2(field) or _is_blob_v2(existing)):
            continue
        for key, default in _BLOB_THRESHOLDS:
            if key not in (field.metadata or {}):
                continue
            mine = field.metadata[key].decode()
            theirs = (existing.metadata or {}).get(key, str(default).encode()).decode()
            if int(mine) != int(theirs):
                raise OSError(f"Invalid user input: Cannot append data with blob threshold metadata {key.decode()}="
                              f"{int(mine)} for field '{field.name}'; the dataset schema has effective value "
                              f"{int(theirs)}. Blob thresholds for existing columns are stored in the dataset schema.")


def _check_append_schema(target: pa.Schema, given: pa.Schema, allow_subset: bool = False) -> None:
    """Lance's check: no column the dataset lacks, and (with `allow_subset`) only nullable columns
    left out."""
    missing = [f.name for f in target if f.name not in given.names and (not allow_subset or not f.nullable)]
    unexpected = [n for n in given.names if n not in target.names]
    if missing or unexpected:
        raise OSError(
            "Append with different schema: fields did not match, "
            f"missing=[{', '.join(missing)}], unexpected=[{', '.join(unexpected)}]"
        )


def _conform(batch: pa.RecordBatch, target: pa.Schema) -> pa.RecordBatch:
    """The batch in the dataset's column order and types."""
    if batch.schema.equals(target, check_metadata=False):
        return batch
    columns = [batch.column(batch.schema.get_field_index(f.name)) for f in target]
    out = []
    for col, field in zip(columns, target):
        if col.type != field.type and _is_blob_v2(field) and isinstance(col, pa.ExtensionArray):
            col = _blob_reshape(col, field.type)
        elif col.type != field.type and _holds_blob(field.type):
            col = _retype(col, field.type)
        out.append(col if col.type == field.type else col.cast(field.type))
    return pa.RecordBatch.from_arrays(out, schema=target)


def dataset(
    uri: Optional[Union[str, Path]] = None,
    version: Optional[Union[int, str]] = None,
    asof=None,
    block_size: Optional[int] = None,
    commit_lock=None,
    index_cache_size: Optional[int] = None,
    storage_options: Optional[Dict[str, str]] = None,
    default_scan_options: Optional[Dict[str, Any]] = None,
    metadata_cache_size_bytes: Optional[int] = None,
    index_cache_size_bytes: Optional[int] = None,
    read_params: Optional[Dict[str, Any]] = None,
    session=None,
    **kwargs,
) -> LanceDataset:
    """Open a Lance dataset. Mirrors ``lance.dataset``: by ``uri``, or by ``namespace_client`` and
    ``table_id`` (the location the namespace's describe_table gives; when the namespace manages the
    table's versions, the version its list_table_versions / describe_table_version name)."""
    namespace_client = kwargs.pop("namespace_client", None)
    table_id = kwargs.pop("table_id", None)
    kwargs.pop("base_store_params", None)
    has_namespace = namespace_client is not None or table_id is not None
    if uri is not None and has_namespace:
        raise ValueError("Cannot specify both 'uri' and 'namespace_client/table_id'. "
                         "Please provide either 'uri' or both 'namespace_client' and 'table_id'.")
    if uri is None and not has_namespace:
        raise ValueError("Must specify either 'uri' or both 'namespace_client' and 'table_id'.")
    if has_namespace:
        if namespace_client is None or table_id is None:
            raise ValueError("Both 'namespace_client' and 'table_id' must be provided together.")
        from lance_namespace import DescribeTableRequest, DescribeTableVersionRequest, ListTableVersionsRequest

        response = namespace_client.describe_table(DescribeTableRequest(id=table_id, version=None))
        uri = response.location
        if not uri:
            raise ValueError("Namespace did not return a table location")
        managed = getattr(response, "managed_versioning", None) is True
        if response.storage_options is not None:
            storage_options = {**(storage_options or {}), **response.storage_options}
        pinned = version is not None
        if managed and isinstance(version, int):
            described = namespace_client.describe_table_version(DescribeTableVersionRequest(id=table_id,
                                                                                            version=version))
            entry = _field(described, "version")
            version = int(_field(entry, "version"))
        elif managed and version is None and asof is None:
            listed = namespace_client.list_table_versions(ListTableVersionsRequest(id=table_id, descending=True,
                                                                                   limit=1))
            versions = list(_field(listed, "versions") or [])
            if versions:
                version = int(_field(versions[0], "version"))
        ds = dataset(uri, version=version, asof=asof, default_scan_options=default_scan_options,
                     storage_options=storage_options)
        ds._pinned = pinned or asof is not None
        ds._attach_namespace(namespace_client, table_id, managed)
        return ds
    if asof is not None:
        ds = LanceDataset(uri, session=session, storage_options=storage_options)
        ts = asof if isinstance(asof, datetime) else datetime.fromisoformat(str(asof))
        candidates = [v for v in ds.versions() if v["timestamp"] <= ts]
        if not candidates:
            raise ValueError(f"no version of {uri} at or before {asof}")
        return LanceDataset(uri, version=candidates[-1]["version"], session=session,
                            storage_options=storage_options)
    return LanceDataset(uri, version=version, default_scan_options=default_scan_options,
                        storage_options=storage_options, index_cache_size=index_cache_size,
                        index_cache_size_bytes=index_cache_size_bytes,
                        metadata_cache_size_bytes=metadata_cache_size_bytes, session=session)


def __getattr__(name: str):
    """pylance names this module does not implement import as placeholders (see _stubs.py)."""
    if name.startswith("__"):
        raise AttributeError(name)
    from nanolance.lance._stubs import placeholder

    value = placeholder(f"lance.dataset.{name}")
    globals()[name] = value
    return value
