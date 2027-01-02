# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Yoav Bendor
"""``lance.fragment`` as nanolance implements it: LanceFragment, its metadata records, and the writes
a distributed job makes fragment by fragment (``LanceFragment.create``, ``write_fragments``,
``delete``, ``merge_columns``, ``update_columns``) for ``LanceDataset.commit`` to publish."""

from __future__ import annotations

import json
import os
import warnings
import dataclasses
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import TYPE_CHECKING, Any, Callable, Dict, Iterable, Iterator, List, Optional, Tuple, Union

import pyarrow as pa
import pyarrow.dataset

from nanolance import _nanolance
from nanolance.lance._errors import native, unsupported
from nanolance.lance._session import session_for_write

if TYPE_CHECKING:  # pragma: no cover
    from nanolance.lance.dataset import LanceDataset
    from nanolance.lance.schema import LanceSchema

DEFAULT_MAX_BYTES_PER_FILE = 90 * 1024 * 1024 * 1024


class _CallableStr(str):
    """``DataFile.path`` used to be a method: calling it still works, with a warning."""

    def __call__(self):
        warnings.warn("DataFile.path() is deprecated, use DataFile.path instead", DeprecationWarning)
        return self

    def __reduce__(self):
        return (str, (str(self),))


@dataclass
class DataFile:
    """A data file of a fragment: its path (relative to ``data/``), the field ids it holds and where."""

    _path: str
    fields: List[int]
    column_indices: List[int] = field(default_factory=list)
    file_major_version: int = 0
    file_minor_version: int = 0
    file_size_bytes: Optional[int] = None
    base_id: Optional[int] = None
    file_metadata_size_bytes: Optional[int] = None  # pylance 15's field; nanolance does not record it

    def __init__(self, path: str, fields: List[int], column_indices: Optional[List[int]] = None,
                 file_major_version: int = 0, file_minor_version: int = 0, file_size_bytes: Optional[int] = None,
                 base_id: Optional[int] = None, file_metadata_size_bytes: Optional[int] = None):
        self._path = path
        self.fields = fields
        self.column_indices = column_indices or []
        self.file_major_version = file_major_version
        self.file_minor_version = file_minor_version
        self.file_size_bytes = file_size_bytes
        self.base_id = base_id
        self.file_metadata_size_bytes = file_metadata_size_bytes

    def __repr__(self) -> str:
        return (f"DataFile(path='{self._path}', fields={self.fields}, column_indices={self.column_indices}, "
                f"file_major_version={self.file_major_version}, file_minor_version={self.file_minor_version}, "
                f"file_size_bytes={self.file_size_bytes})")

    @property
    def path(self) -> str:
        return _CallableStr(self._path)

    def field_ids(self) -> List[int]:
        warnings.warn("DataFile.field_ids is deprecated, use DataFile.fields instead", DeprecationWarning)
        return self.fields

    @classmethod
    def create(cls, dataset: "LanceDataset", path: str, *, base_id: Optional[int] = None) -> "DataFile":
        """The record of a Lance file already in the dataset's ``data/`` directory: its columns matched
        to the dataset's fields by name."""
        from nanolance.lance.base_path import _base_data_dir

        full = os.path.join(_base_data_dir(dataset.uri, dataset._info.get("base_paths", []), base_id), path)
        if "://" not in full and not os.path.exists(full):
            raise OSError(f"Not found: {full}")
        # The footer's top-level names and version are enough (read natively: an s3:// file has no local
        # path for the Python reader), and all a file with a blob column offers on its own.
        with native():
            names, major, minor = _nanolance._file_top_fields(full)
            file_size = _nanolance._file_size(full)
        fields, indices = [], []
        by_name = {f.name(): f for f in dataset.lance_schema.fields()}
        column = 0
        for name in names:
            lance_field = by_name.get(name)
            if lance_field is None:
                raise ValueError(f"Field '{name}' not found in the dataset schema")
            # A Blob v2 column is one column of descriptors, whatever its logical children.
            blob = lance_field.metadata.get("ARROW:extension:name") == "lance.blob.v2"
            for f in [lance_field] if blob else _pre_order(lance_field):
                fields.append(f.id())
                indices.append(column)
                column += 1
        return cls(path, fields, indices, major, minor, file_size)


def _pre_order(f) -> List[Any]:
    out = [f]
    for c in f.children():
        out.extend(_pre_order(c))
    return out


class DeletionFile:
    """A fragment's deletion file: ``_deletions/{fragment}-{read_version}-{id}.{arrow|bin}``."""

    __slots__ = ("read_version", "id", "file_type", "num_deleted_rows", "base_id")

    def __init__(self, read_version: int, id: int, file_type: str, num_deleted_rows: int,
                 base_id: Optional[int] = None):
        if file_type not in ("array", "bitmap"):
            raise ValueError(f"Invalid deletion file type: {file_type}")
        self.read_version = int(read_version)
        self.id = int(id)
        self.file_type = file_type
        self.num_deleted_rows = int(num_deleted_rows)
        self.base_id = None if base_id is None else int(base_id)

    def path(self, fragment_id: int, base_uri: Optional[str] = None) -> str:
        suffix = "arrow" if self.file_type == "array" else "bin"
        name = f"_deletions/{fragment_id}-{self.read_version}-{self.id}.{suffix}"
        return name if base_uri is None else f"{base_uri.rstrip('/')}/{name}"

    def asdict(self) -> dict:
        return {"read_version": self.read_version, "id": self.id, "file_type": self.file_type,
                "num_deleted_rows": self.num_deleted_rows, "base_id": self.base_id}

    def json(self) -> str:
        return json.dumps(self.asdict())

    @staticmethod
    def from_json(data: str) -> "DeletionFile":
        return DeletionFile(**json.loads(data))

    def __eq__(self, other) -> bool:
        return isinstance(other, DeletionFile) and self.asdict() == other.asdict()

    def __hash__(self) -> int:
        return hash(tuple(self.asdict().values()))

    def __repr__(self) -> str:
        return f"DeletionFile(type='{self.file_type}', num_deleted_rows={self.num_deleted_rows})"

    def __reduce__(self):
        return (DeletionFile, (self.read_version, self.id, self.file_type, self.num_deleted_rows, self.base_id))


class RowIdMeta:
    """A fragment's stable row ids, as Lance stores them inline: a serialized RowIdSequence."""

    def __init__(self, inline: bytes = b""):
        self._inline = bytes(inline)

    def asdict(self) -> dict:
        return {"Inline": list(self._inline)}

    def json(self) -> str:
        return json.dumps({"Inline": list(self._inline)}, separators=(",", ":"))

    @staticmethod
    def from_dict(d: dict) -> "RowIdMeta":
        if "Inline" not in d:
            raise unsupported("row ids kept in an external file")
        return RowIdMeta(bytes(d["Inline"]))

    @staticmethod
    def from_json(data: str) -> "RowIdMeta":
        return RowIdMeta.from_dict(json.loads(data))

    def __eq__(self, other) -> bool:
        return isinstance(other, RowIdMeta) and self._inline == other._inline

    def __hash__(self) -> int:
        return hash(self._inline)

    def __repr__(self) -> str:
        return f"<lance.fragment.RowIdMeta object at {hex(id(self))}>"

    def __reduce__(self):
        return (RowIdMeta, (self._inline,))


class RowDatasetVersionMeta:
    """The versions a fragment's rows were created / last updated at: a serialized
    RowDatasetVersionSequence."""

    def __init__(self, inline: bytes = b""):
        self._inline = bytes(inline)

    def asdict(self):
        raise NotImplementedError("PyRowDatasetVersionMeta.asdict is not yet supported.")

    def json(self) -> str:
        return json.dumps({"inline": list(self._inline)}, separators=(",", ":"))

    @staticmethod
    def from_json(data: str) -> "RowDatasetVersionMeta":
        d = json.loads(data)
        if "inline" not in d:
            raise unsupported("row versions kept in an external file")
        return RowDatasetVersionMeta(bytes(d["inline"]))

    def versions(self) -> List[int]:
        return list(_nanolance._version_sequence_decode(self._inline))

    def __eq__(self, other) -> bool:
        return isinstance(other, RowDatasetVersionMeta) and self._inline == other._inline

    def __hash__(self) -> int:
        return hash(self._inline)

    def __repr__(self) -> str:
        return f"<lance.fragment.RowDatasetVersionMeta object at {hex(id(self))}>"

    def __reduce__(self):
        return (RowDatasetVersionMeta.from_json, (self.json(),))


def _row_id_values(row_ids) -> List[int]:
    if isinstance(row_ids, pa.ChunkedArray):
        row_ids = row_ids.combine_chunks()
    if isinstance(row_ids, pa.Array):
        if not pa.types.is_integer(row_ids.type):
            raise TypeError(f"Row ids must be an array of integers, got {row_ids.type}")
        if row_ids.null_count:
            raise ValueError("Row ids must not be null")
        values = row_ids.to_pylist()
        if any(v < 0 for v in values):
            raise ValueError("Row ids must fit in uint64: found a negative value")
        return values
    if isinstance(row_ids, range):
        if len(row_ids) and min(row_ids[0], row_ids[-1]) < 0:
            raise ValueError("Row ids must be non-negative")
        return list(row_ids)
    try:
        iterator = iter(row_ids)
    except TypeError:
        raise TypeError(f"Row ids must be an iterable of integers, got {type(row_ids).__name__}") from None
    values = []
    for v in iterator:
        if v is None:
            raise ValueError("Row ids must not be null")
        if not isinstance(v, int) or isinstance(v, bool):
            raise TypeError(f"Row ids must be an iterable of integers, got element {type(v).__name__}")
        if v < 0 or v >= 1 << 64:
            raise ValueError("Row ids must be non-negative integers that fit in uint64")
        values.append(v)
    return values


class RowIdSequence:
    """The stable row ids of a fragment, in row order. Build one from any iterable of unique
    integers; ``to_inline_metadata`` gives the ``FragmentMetadata.row_id_meta`` that carries it."""

    def __init__(self, row_ids=()):
        values = _row_id_values(row_ids)
        if len(set(values)) != len(values):
            raise ValueError("Row ids must be unique")
        self._values = values

    @staticmethod
    def from_inline_metadata(meta: RowIdMeta) -> "RowIdSequence":
        sequence = RowIdSequence.__new__(RowIdSequence)
        sequence._values = list(_nanolance._row_id_sequence_decode(meta._inline))
        return sequence

    def to_inline_metadata(self) -> RowIdMeta:
        return RowIdMeta(_nanolance._row_id_sequence_encode(self._values))

    def to_pyarrow(self) -> pa.Array:
        return pa.array(self._values, pa.uint64())

    def __iter__(self):
        return iter(list(self._values))

    def __len__(self) -> int:
        return len(self._values)

    def __eq__(self, other) -> bool:
        return isinstance(other, RowIdSequence) and self._values == other._values

    __hash__ = None

    def __repr__(self) -> str:
        if len(self._values) <= 10:
            return f"RowIdSequence({self._values})"
        head = ", ".join(str(v) for v in self._values[:10])
        return f"RowIdSequence([{head}, ...], len={len(self._values)})"

    def __reduce__(self):
        return (RowIdSequence, (list(self._values),))


def _profile_repr(obj, lance15_fields: Tuple[str, ...]) -> str:
    """A dataclass's repr as the installed pylance prints it: the fields Lance 15 added are shown only
    under the lance15 profile (pylance 12's repr, which tests compare against, has none of them)."""
    hidden = () if _nanolance.get_compat() == "lance15" else lance15_fields
    shown = ", ".join(f"{f.name}={getattr(obj, f.name)!r}" for f in dataclasses.fields(obj)
                      if f.repr and f.name not in hidden)
    return f"{type(obj).__qualname__}({shown})"


@dataclass
class FragmentMetadata:
    """A fragment as a manifest records it: its id, data files, row count and deletion file."""

    id: int
    files: List[DataFile]
    physical_rows: int
    deletion_file: Optional[DeletionFile] = None
    row_id_meta: Optional[Any] = None
    created_at_version_meta: Optional[Any] = None
    last_updated_at_version_meta: Optional[Any] = None
    overlays: List[Any] = field(default_factory=list)
    clustering_id: Optional[int] = None  # pylance 15's fields; nanolance records neither
    metadata: Dict[str, str] = field(default_factory=dict)

    def __repr__(self) -> str:
        return _profile_repr(self, ("clustering_id", "metadata"))

    @property
    def num_deletions(self) -> int:
        return 0 if self.deletion_file is None else self.deletion_file.num_deleted_rows

    @property
    def num_rows(self) -> int:
        return self.physical_rows - self.num_deletions

    def data_files(self) -> List[DataFile]:
        warnings.warn("FragmentMetadata.data_files is deprecated. Use .files instead.", DeprecationWarning)
        return self.files

    def to_json(self) -> dict:
        from nanolance import _nanolance

        lance15 = _nanolance.get_compat() == "lance15"  # Lance 15's JSON adds three keys

        def file_json(f: DataFile) -> dict:
            d = asdict(f)
            d["path"] = d.pop("_path")
            if not lance15:
                del d["file_metadata_size_bytes"]
            return d

        out = dict(
            id=self.id,
            files=[file_json(f) for f in self.files],
            overlays=[_overlay_json(o, file_json) for o in self.overlays],
            physical_rows=self.physical_rows,
            deletion_file=None if self.deletion_file is None else self.deletion_file.asdict(),
            row_id_meta=None if self.row_id_meta is None else {"Inline": list(self.row_id_meta._inline)},
            created_at_version_meta=None if self.created_at_version_meta is None
            else {"inline": list(self.created_at_version_meta._inline)},
            last_updated_at_version_meta=None if self.last_updated_at_version_meta is None
            else {"inline": list(self.last_updated_at_version_meta._inline)},
        )
        if lance15:
            out.update(clustering_id=self.clustering_id, metadata=dict(self.metadata))
        return out

    @staticmethod
    def from_json(json_data: str) -> "FragmentMetadata":
        data = json.loads(json_data)
        deletion = data.get("deletion_file")
        if deletion is not None:
            deletion = DeletionFile(**deletion)
        overlays = [_overlay_from_json(o) for o in data.get("overlays") or []]
        row_ids = data.get("row_id_meta")
        created = data.get("created_at_version_meta")
        updated = data.get("last_updated_at_version_meta")
        return FragmentMetadata(
            id=data["id"], files=[DataFile(**f) for f in data["files"]], physical_rows=data["physical_rows"],
            deletion_file=deletion, row_id_meta=None if row_ids is None else RowIdMeta.from_dict(row_ids),
            created_at_version_meta=None if created is None else RowDatasetVersionMeta.from_json(json.dumps(created)),
            last_updated_at_version_meta=None if updated is None
            else RowDatasetVersionMeta.from_json(json.dumps(updated)), overlays=overlays,
            clustering_id=data.get("clustering_id"), metadata=dict(data.get("metadata") or {}))


def _overlay_json(o, file_json) -> dict:
    """A DataOverlayFile as pylance's to_json writes it: offsets as plain (per-field) lists."""
    from nanolance.lance._transactions import _overlay_offsets

    _, offsets = _overlay_offsets(o.offsets)
    return {"data_file": file_json(o.data_file), "offsets": offsets, "committed_version": o.committed_version}


def _overlay_from_json(d: dict):
    from nanolance.lance._transactions import LanceOperation
    from nanolance.lance.bitmap import Bitmap

    offsets = d["offsets"]
    if offsets and isinstance(offsets[0], list):
        offsets = [Bitmap(o) for o in offsets]
    else:
        offsets = Bitmap(offsets)
    return LanceOperation.DataOverlayFile(DataFile(**d["data_file"]), offsets, d.get("committed_version"))


class LanceFragment(pa.dataset.Fragment):
    """One fragment of a dataset version. Mirrors ``lance.LanceFragment``."""

    def __init__(self, dataset: "LanceDataset", fragment_id: Optional[int], *, fragment=None,
                 _info: Optional[dict] = None, **kwargs):
        if fragment_id is None:
            raise ValueError("Either fragment or fragment_id must be specified")
        self._ds = dataset
        self._id = int(fragment_id)
        if _info is None:
            _info = next((f for f in dataset._info["fragments"] if f["id"] == self._id), None)
            if _info is None:
                raise ValueError(f"Fragment id does not exist: {fragment_id}")
        self._info = _info

    # ── uncommitted writes ────────────────────────────────────────────────────────────────────────

    @staticmethod
    def create(dataset_uri: Union[str, Path], data, fragment_id: Optional[int] = None,
               schema: Optional[pa.Schema] = None, max_rows_per_group: Optional[int] = 1024, progress=None,
               mode: str = "append", *, data_storage_version: Optional[str] = None,
               use_legacy_format: Optional[bool] = None, storage_options: Optional[Dict[str, str]] = None,
               namespace_client=None, table_id=None, session=None) -> FragmentMetadata:
        """Write ``data`` as one fragment's data file, uncommitted: commit it with
        ``LanceOperation.Append`` or ``Overwrite``."""
        _check_namespace(namespace_client, table_id)
        session_for_write(dataset_uri, session)
        from nanolance.lance.dataset import _register_storage

        _register_storage(dataset_uri, storage_options)
        data_storage_version = _storage_version(data_storage_version, use_legacy_format)
        fragments, _ = _write_uncommitted(data, dataset_uri, schema, mode=mode, max_rows_per_file=None,
                                          max_bytes_per_file=None, progress=progress,
                                          data_storage_version=data_storage_version, single=True,
                                          fragment_id=fragment_id)
        fragment = fragments[0]
        if fragment_id is not None:
            fragment.id = int(fragment_id)
        return fragment

    @staticmethod
    def create_from_file(filename: str, dataset: "LanceDataset", fragment_id: int) -> FragmentMetadata:
        """The fragment of a Lance file already in the dataset's ``data/`` directory."""
        f = DataFile.create(dataset, filename)
        with native():
            rows = _nanolance._file_info(os.path.join(dataset.uri, "data", filename))[0]
        return FragmentMetadata(id=int(fragment_id), files=[f], physical_rows=int(rows))

    def delete(self, predicate: str) -> Optional[FragmentMetadata]:
        """The fragment with the rows where ``predicate`` holds deleted (a new deletion file; the data
        files are untouched), or None when no row would be left."""
        from nanolance.lance.dataset import _filter_sql

        with native():
            message = _nanolance._fragment_delete(self._ds._uri, self._ds.version, self._id, _filter_sql(predicate),
                                                  [])
        return None if message is None else _decode_fragment(message)

    def delete_rows(self, offsets: Iterable[int]) -> Optional[FragmentMetadata]:
        """The fragment with the rows at these physical offsets deleted, or None when none is left."""
        with native():
            message = _nanolance._fragment_delete(self._ds._uri, self._ds.version, self._id, None,
                                                  [int(o) for o in offsets])
        return None if message is None else _decode_fragment(message)

    def merge_columns(self, value_func, columns: Optional[List[str]] = None, batch_size: Optional[int] = None,
                      reader_schema: Optional[pa.Schema] = None) -> Tuple[FragmentMetadata, "LanceSchema"]:
        """New columns for this fragment, uncommitted: from SQL expressions (``{name: expr}``), a
        function of each batch of the fragment (``columns`` read), or data (one row per row).
        Commit the fragments with ``LanceOperation.Merge`` and the schema returned."""
        from nanolance.lance.udf import BatchUDF, normalize_transform

        transforms = normalize_transform(value_func, self, columns, reader_schema)
        if isinstance(transforms, BatchUDF) and transforms.cache is not None:
            raise ValueError("A checkpoint file cannot be used when applying a UDF with "
                             "LanceFragment.merge_columns.  You must apply your own checkpointing for "
                             "fragment-level operations.")
        if isinstance(transforms, dict):
            from nanolance.lance.dataset import _warn_mixed_format

            _warn_mixed_format(self._ds._info, self._ds._uri)
            with native():
                message, fields = _nanolance._fragment_add_columns_sql(
                    self._ds._uri, self._ds.version, self._id, [(str(k), str(v)) for k, v in transforms.items()],
                    self._ds.max_field_id)
            from nanolance.lance.schema import LanceSchema

            base = self._ds.lance_schema
            return _decode_fragment(message), LanceSchema._from_messages(list(base._messages) + list(fields),
                                                                         base._metadata)
        table = self._new_columns(transforms, columns, batch_size)
        return self._write_columns(table, replace=False)

    def merge(self, data_obj, left_on: str, right_on: Optional[str] = None,
              schema=None) -> Tuple[FragmentMetadata, "LanceSchema"]:
        """This fragment left-joined with ``data_obj`` on ``left_on`` = ``right_on``: the right side's
        other columns become new columns (null where no row matches)."""
        from nanolance.lance.dataset import _coerce_reader_raw as _coerce_reader  # JSON as text, like a scan

        right_on = left_on if right_on is None else right_on
        right = _coerce_reader(data_obj, schema).read_all()
        if right_on not in right.schema.names:
            raise OSError(f"Invalid user input: Column {right_on} does not exist in the right side fragment")
        keys = self._left_keys(left_on)
        take = _match(keys, right.column(right_on))
        added = right.drop_columns([right_on]).take(take)
        return self._write_columns(added, replace=False)

    def update_columns(self, data_obj, left_on: str = "_rowid", right_on: Optional[str] = None, schema=None, *,
                       with_offsets: bool = False):
        """New values for existing columns, uncommitted: each row matching a row of ``data_obj`` on
        ``left_on`` = ``right_on`` takes its values; the rest keep theirs. Commit with
        ``LanceOperation.Update(updated_fragments=..., fields_modified=...)``."""
        from nanolance.lance.dataset import _coerce_reader_raw as _coerce_reader  # JSON as text, like a scan

        right_on = left_on if right_on is None else right_on
        names = self._ds._data_schema.names
        if left_on not in names and left_on not in ("_rowid", "_rowaddr"):
            raise ValueError(f"Invalid user input: Column {left_on} does not exist in the left side fragment")
        right = _coerce_reader(data_obj, schema).read_all()
        if right_on not in right.schema.names:
            raise ValueError(f"Invalid user input: Column {right_on} does not exist in the right side fragment")
        write = [n for n in right.schema.names if n != right_on]
        for name in write:
            if name in ("_rowid", "_rowaddr"):
                raise ValueError(f"Invalid user input: Column {name} is a reversed metadata column and cannot "
                                 "be updated")
            if name not in names:
                raise ValueError(f"Invalid user input: Column {name} in right side fragment does not exist in "
                                 "left side fragment")
        current = self._live_table(write + ([left_on] if left_on not in ("_rowid", "_rowaddr") else []),
                                   with_row_id=left_on == "_rowid", with_row_address=left_on == "_rowaddr")
        from nanolance.lance.dataset import _holds_blob

        target = self._ds._data_schema
        for name in write:
            if _holds_blob(target.field(name).type):
                raise unsupported("LanceFragment.update_columns of a blob column")
        rows = _match(current.column(left_on), right.column(right_on)).to_pylist()
        matched = [i for i, t in enumerate(rows) if t is not None]
        columns = []
        for name in write:
            # Each row's value: the old one, or the matching row's -- taken from both, one after the other.
            old = current.column(name).combine_chunks()
            new = right.column(name).combine_chunks()
            if new.type != old.type:
                new = new.cast(old.type)
            index = pa.array([len(old) + t if t is not None else i for i, t in enumerate(rows)], pa.int64())
            columns.append(pa.concat_arrays([old, new]).take(index))
        table = pa.table(columns, schema=pa.schema([current.schema.field(n) for n in write]))
        metadata, fields_modified = self._write_columns(table, replace=True)
        if with_offsets:
            live = self._live_offsets()
            from nanolance.lance.bitmap import Bitmap

            return metadata, fields_modified, Bitmap([live[i] for i in matched]).serialize()
        return metadata, fields_modified

    def validate(self) -> None:
        """Check the fragment's files agree with each other and with the manifest."""
        seen = set()
        for f in self.metadata.files:
            if len(f.fields) != len(f.column_indices):
                raise OSError(f"Corrupt fragment {self._id}: data file {f.path} has {len(f.fields)} fields and "
                              f"{len(f.column_indices)} column indices")
            for field_id in f.fields:
                if field_id >= 0 and field_id in seen:
                    raise OSError(f"Corrupt fragment {self._id}: field {field_id} is in more than one data file")
                seen.add(field_id)
        self.count_rows()

    # ── helpers for the writes above ──────────────────────────────────────────────────────────────

    def _live_table(self, columns, with_row_id=False, with_row_address=False, batch_size=None) -> pa.Table:
        return self.scanner(columns=columns, with_row_id=with_row_id, with_row_address=with_row_address,
                            batch_size=batch_size).to_table()

    def _live_offsets(self) -> List[int]:
        addresses = self.scanner(columns=[], with_row_address=True).to_table().column("_rowaddr").to_pylist()
        return [a & 0xFFFFFFFF for a in addresses]

    def _left_keys(self, left_on: str) -> pa.ChunkedArray:
        if left_on in ("_rowid", "_rowaddr"):
            table = self._live_table([], with_row_id=left_on == "_rowid", with_row_address=left_on == "_rowaddr")
        else:
            if left_on not in self._ds._data_schema.names:
                raise OSError(f"Invalid user input: Column {left_on} does not exist in the left side fragment")
            table = self._live_table([left_on])
        return table.column(left_on)

    def _new_columns(self, transforms, columns, batch_size, cache=None) -> pa.Table:
        """The new columns' values for the fragment's live rows, in order. With `cache` (a UDF's
        checkpoint), a batch computed before is taken from it, and each one computed is kept there."""
        from nanolance.lance.udf import BatchUDF

        if isinstance(transforms, dict):
            raise unsupported("LanceFragment.merge_columns with SQL expressions")
        if isinstance(transforms, BatchUDF):
            read = None
            with_row_id = with_row_address = False
            if columns is not None:
                read = [c for c in columns if c not in ("_rowid", "_rowaddr")]
                with_row_id = "_rowid" in columns
                with_row_address = "_rowaddr" in columns
            batches = []
            index = -1
            for batch in self.scanner(columns=read, with_row_id=with_row_id, with_row_address=with_row_address,
                                      batch_size=batch_size).to_batches():
                if batch.num_rows == 0:
                    continue
                index += 1
                info = None if cache is None else cache.BatchInfo(self._id, index)
                out = None if cache is None else cache.get_batch(info)
                if out is None:
                    out = transforms._call(batch)
                    if cache is not None:
                        cache.insert_batch(info, out)
                if out.num_rows != batch.num_rows:
                    raise ValueError(f"The UDF returned {out.num_rows} rows for a batch of {batch.num_rows}")
                batches.append(out)
            return pa.Table.from_batches(batches, schema=transforms.output_schema)
        reader = transforms
        return pa.Table.from_batches(list(reader), schema=reader.schema)

    def _write_columns(self, live: pa.Table, replace: bool):
        """Write `live` (a value per live row) as a new data file of this fragment: deleted rows take
        a copy of a live row, so a column stays as non-nullable as its values."""
        if live.num_rows != self.count_rows():
            raise ValueError(f"Expected {self.count_rows()} rows for fragment {self._id}, got {live.num_rows}")
        physical = self.physical_rows
        if physical != live.num_rows:
            offsets = self._live_offsets()
            take, at = [], 0
            for row in range(physical):
                if at < len(offsets) and offsets[at] == row:
                    take.append(at)
                    at += 1
                else:
                    take.append(min(at, len(offsets) - 1))
            live = live.take(pa.array(take, pa.int64()))
        from nanolance.lance.dataset import _coerce_reader

        reader = _coerce_reader(live.combine_chunks())  # JSON columns as the JSONB Lance stores
        from nanolance.lance.dataset import _warn_mixed_format

        _warn_mixed_format(self._ds._info, self._ds._uri)
        with native():
            message, fields, written = _nanolance._fragment_write_columns(
                self._ds._uri, self._ds.version, self._id, reader, replace, self._ds.max_field_id)
        metadata = _decode_fragment(message)
        if replace:
            return metadata, [int(i) for i in written]
        from nanolance.lance.schema import LanceSchema

        base = self._ds.lance_schema
        return metadata, LanceSchema._from_messages(list(base._messages) + list(fields), base._metadata)

    # ── reads ─────────────────────────────────────────────────────────────────────────────────────

    @property
    def fragment_id(self) -> int:
        return self._id

    @property
    def metadata(self) -> FragmentMetadata:
        messages = self._ds._fragment_messages()
        return _decode_fragment(messages[self._id])

    @property
    def physical_rows(self) -> int:
        return int(self._info["physical_rows"])

    @property
    def num_deletions(self) -> int:
        return int(self._info["deleted_rows"])

    def count_rows(self, filter=None) -> int:
        if filter is not None:
            return self.scanner(filter=filter).count_rows()
        return self.physical_rows - self.num_deletions

    @property
    def schema(self) -> pa.Schema:
        return self._ds._data_schema

    def data_files(self) -> List[DataFile]:
        return self.metadata.files

    def deletion_file(self) -> Optional[str]:
        return self._info["deletion_file"] or None

    @property
    def files(self) -> List[DataFile]:
        return self.metadata.files

    def scanner(self, columns=None, batch_size=None, filter=None, limit=None, offset=None, with_row_id=False,
                with_row_address=False, **kwargs):
        from nanolance.lance.dataset import LanceScanner

        return LanceScanner(self._ds, columns=columns, batch_size=batch_size, filter=filter, limit=limit,
                            offset=offset, fragments=[self._id], with_row_id=with_row_id,
                            with_row_address=with_row_address, **kwargs)

    def to_table(self, columns=None, filter=None, limit=None, offset=None, with_row_id=False,
                 with_row_address=False, **kwargs) -> pa.Table:
        return self.scanner(columns=columns, filter=filter, limit=limit, offset=offset, with_row_id=with_row_id,
                            with_row_address=with_row_address, **kwargs).to_table()

    def to_pandas(self, columns=None, filter=None, limit=None, offset=None, batch_size=None, with_row_id=False,
                  with_row_address=False, blob_mode: str = "lazy", order_by=None, **kwargs):
        """This fragment as a pandas DataFrame; ``kwargs`` go to ``pyarrow.Table.to_pandas``."""
        return self.scanner(columns=columns, filter=filter, limit=limit, offset=offset, batch_size=batch_size,
                            with_row_id=with_row_id, with_row_address=with_row_address,
                            order_by=order_by).to_pandas(blob_mode=blob_mode, **kwargs)

    def to_batches(self, columns=None, batch_size=None, filter=None, limit=None, offset=None, with_row_id=False,
                   **kwargs) -> Iterator[pa.RecordBatch]:
        return self.scanner(columns=columns, batch_size=batch_size, filter=filter, limit=limit, offset=offset,
                            with_row_id=with_row_id, **kwargs).to_batches()

    def head(self, num_rows: int) -> pa.Table:
        return self.to_table(limit=num_rows)

    # pyarrow.dataset.Fragment's other members, overridden (see LanceDataset).
    @property
    def physical_schema(self) -> pa.Schema:
        raise NotImplementedError("Not implemented yet for LanceFragment")

    @property
    def partition_expression(self):
        raise NotImplementedError("Not implemented yet for LanceFragment")

    def take(self, indices, columns=None) -> pa.Table:
        addresses = [(self._id << 32) | int(i) for i in indices]
        return self._ds._take_rows(addresses, columns=columns)

    def open_session(self, columns=None, with_row_address=None) -> "FragmentSession":
        """A session over this fragment's `columns`, for repeated takes (pylance's FragmentSession)."""
        return FragmentSession(self, columns, with_row_address)

    def __repr__(self) -> str:
        return f"LanceFragment(id={self._id})"

    def __reduce__(self):
        return (_restore_fragment, (self._ds.uri, self._ds.version, self._id,
                                    getattr(self._ds, "_storage_options", None)))



class FragmentSession:
    """Repeated takes from one fragment over the same columns; `_rowaddr` (the rows' addresses) is
    added when asked for, as pylance's session does."""

    def __init__(self, fragment: LanceFragment, columns=None, with_row_address=None):
        self._fragment = fragment
        self._columns = None if columns is None else [str(c) for c in columns]
        self._with_row_address = bool(with_row_address)

    def take(self, indices) -> pa.Table:
        indices = [int(i) for i in indices]
        rows = self._fragment.metadata.physical_rows
        for i in indices:  # pylance's session: a negative index is an OverflowError, one past the rows an OSError
            if i < 0:
                raise OverflowError("out of range integral type conversion attempted")
            if i >= rows:
                raise OSError(f"Invalid user input: Invalid read params Indices({i}) for fragment with {rows} "
                              "addressable rows")
        table = self._fragment.take(indices, columns=self._columns)
        if self._with_row_address:
            addresses = [(self._fragment._id << 32) | i for i in indices]
            table = table.append_column("_rowaddr", pa.array(addresses, pa.uint64()))
        return table


def _restore_fragment(uri: str, version: int, fragment_id: int, storage_options=None) -> LanceFragment:
    from nanolance.lance.dataset import LanceDataset

    return LanceDataset(uri, version=version, storage_options=storage_options).get_fragment(fragment_id)


def _decode_fragment(message: bytes) -> FragmentMetadata:
    from nanolance.lance._transactions import _fragment

    return _fragment(bytes(message))


def _match(left: Union[pa.Array, pa.ChunkedArray], right: Union[pa.Array, pa.ChunkedArray]) -> pa.Array:
    """For each left key, the row of the right side with that key (its last), or null."""
    index: Dict[Any, int] = {}
    for row, key in enumerate(right.to_pylist()):
        if key is not None:
            index[key] = row
    return pa.array([None if k is None else index.get(k) for k in left.to_pylist()], pa.int64())


def _check_namespace(namespace_client, table_id) -> None:
    if (namespace_client is None) != (table_id is None):
        raise ValueError("Both 'namespace_client' and 'table_id' must be provided together.")
    if namespace_client is not None:
        raise unsupported("namespaces")


def _storage_version(data_storage_version: Optional[str], use_legacy_format: Optional[bool]) -> Optional[str]:
    if use_legacy_format is not None:
        warnings.warn("use_legacy_format is deprecated, use data_storage_version instead", DeprecationWarning)
        data_storage_version = "legacy" if use_legacy_format else "stable"
    return data_storage_version


def _write_uncommitted(data, dataset_uri, schema, *, mode: str, max_rows_per_file: Optional[int],
                       max_bytes_per_file: Optional[int], progress, data_storage_version: Optional[str],
                       single: bool = False, external_blob_mode: str = "reference",
                       allow_external_blob_outside_bases: bool = False, base_setup=None, fragment_id=None):
    """Write `data` as data files under `dataset_uri` without committing them: the fragments (ids 0,
    to be assigned at commit) and the schema they were written with (a LanceSchema)."""
    from nanolance.lance.dataset import LanceDataset, _coerce_reader, _path_of, _stage_write
    from nanolance.lance.schema import LanceSchema

    if mode not in ("append", "create", "overwrite"):
        raise ValueError(f"Invalid mode: {mode}")
    if data_storage_version not in (None, "stable", "2.2", "next"):
        raise unsupported(f"data_storage_version={data_storage_version!r} (nanolance writes 2.2)")
    path = _path_of(dataset_uri if not isinstance(dataset_uri, Path) else str(dataset_uri))
    if mode == "append":
        from nanolance.lance.dataset import _latest_info, _warn_mixed_format

        _warn_mixed_format(_latest_info(path), path)
    reader = _coerce_reader(data, schema)
    if single and (len(reader.schema) == 0):
        raise OSError("Invalid user input: Cannot write a fragment without any columns")
    writer, wrote_rows = _stage_write(path, reader, mode="append" if mode == "append" else "overwrite",
                                      max_rows_per_file=max_rows_per_file, max_bytes_per_file=max_bytes_per_file,
                                      external_blob_mode=external_blob_mode,
                                      allow_external_blob_outside_bases=allow_external_blob_outside_bases,
                                      keep_empty=False, setup=base_setup, progress=progress, fragment_id=fragment_id)
    with native():
        messages, fields = writer.take(False)
    fragments = [_decode_fragment(m) for m in messages]
    if single:
        if wrote_rows == 0 or not fragments:
            raise OSError("Invalid user input: Cannot write a fragment with no rows")
        if len(fragments) > 1:  # one fragment, however many files the writer cut
            raise OSError("LanceFragment.create wrote more than one data file")
    lance_schema = LanceSchema._from_messages(list(fields), {k.decode(): v.decode()
                                                             for k, v in (reader.schema.metadata or {}).items()})
    return fragments, lance_schema


def write_fragments(data, dataset_uri, schema: Optional[pa.Schema] = None, *, return_transaction: bool = False,
                    mode: str = "append", max_rows_per_file: int = 1024 * 1024,
                    max_rows_per_group: Optional[int] = 1024, max_bytes_per_file: int = DEFAULT_MAX_BYTES_PER_FILE,
                    progress=None, data_storage_version: Optional[str] = None,
                    use_legacy_format: Optional[bool] = None, storage_options: Optional[Dict[str, str]] = None,
                    enable_stable_row_ids: bool = False, target_bases=None, target_all_bases=None,
                    initial_bases=None, base_store_params=None, external_blob_mode: str = "reference",
                    allow_external_blob_outside_bases: bool = False, namespace_client=None, table_id=None,
                    session=None):
    """Write ``data`` into one or more fragments, uncommitted (a distributed write's per-worker step):
    their FragmentMetadata, or with ``return_transaction`` the Transaction that commits them."""
    from nanolance.lance._transactions import LanceOperation, Transaction
    from nanolance.lance.dataset import LanceDataset, _base_plan, _exists, _path_of, _register_storage, _set_base_plan

    _check_namespace(namespace_client, table_id)
    session_for_write(dataset_uri, session)
    _register_storage(dataset_uri, storage_options)
    if external_blob_mode not in ("reference", "ingest"):
        raise ValueError(f"Invalid user input: Invalid external blob mode: {external_blob_mode}")
    if external_blob_mode == "ingest" and allow_external_blob_outside_bases:
        raise OSError('Invalid user input: allow_external_blob_outside_bases only applies when '
                      'external_blob_mode="reference"')
    if not isinstance(dataset_uri, (str, Path, LanceDataset)):
        raise TypeError(f"Unknown dataset_uri type {type(dataset_uri)}")
    data_storage_version = _storage_version(data_storage_version, use_legacy_format)
    path = _path_of(dataset_uri)
    exists = _exists(path)
    targets = _base_plan(dataset_uri, path, exists, mode, initial_bases, target_bases, target_all_bases)
    fragments, lance_schema = _write_uncommitted(
        data, dataset_uri, schema, mode=mode, max_rows_per_file=max_rows_per_file,
        max_bytes_per_file=max_bytes_per_file, progress=progress, data_storage_version=data_storage_version,
        external_blob_mode=external_blob_mode, allow_external_blob_outside_bases=allow_external_blob_outside_bases,
        base_setup=lambda writer, exists: _set_base_plan(writer, initial_bases, targets, exists))
    if not return_transaction:
        return fragments
    read_version = LanceDataset(path).latest_version if exists else 0
    if mode == "append":
        operation = LanceOperation.Append(fragments)
    else:
        # A new dataset registers its initial bases with its first version.
        operation = LanceOperation.Overwrite(lance_schema, fragments,
                                             initial_bases=None if exists else initial_bases)
    return Transaction(read_version, operation)


def __getattr__(name: str):
    """pylance names this module does not implement import as placeholders (see _stubs.py)."""
    if name.startswith("__"):
        raise AttributeError(name)
    from nanolance.lance._stubs import placeholder

    value = placeholder(f"lance.fragment.{name}")
    globals()[name] = value
    return value
