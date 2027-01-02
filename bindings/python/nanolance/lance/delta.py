"""`LanceDataset.delta`: the rows and transactions between two versions, as pylance's DatasetDelta.

Rows come from the row-version metadata of the newer version (`_row_created_at_version`,
`_row_last_updated_at_version`, with stable row ids): a row created after the older version is
inserted, a row updated after it (and created before it) is updated. Deleted row ids are the row ids
live at the older version that are gone at the newer one, so a row rewritten by an update is not a
deletion.
"""

from __future__ import annotations

from typing import List

import pyarrow as pa

from nanolance.lance._errors import native

_VERSION_COLUMNS = ("_row_created_at_version", "_row_last_updated_at_version")


class DatasetDelta:
    """A view of differences between two versions. Created by :meth:`LanceDataset.delta`."""

    def __init__(self, begin, end):
        self._begin = begin  # LanceDataset at the older version
        self._end = end  # LanceDataset at the newer version

    def list_transactions(self) -> List:
        """The transactions of the versions begin_version + 1 .. end_version (those with a file)."""
        transactions = []
        for version in range(self._begin.version + 1, self._end.version + 1):
            transaction = self._end.read_transaction(version)
            if transaction is not None:
                transactions.append(transaction)
        return transactions

    def get_inserted_rows(self) -> pa.RecordBatchReader:
        """Rows created after the older version and still live at the newer one."""
        begin, end = self._begin.version, self._end.version
        return self._rows(lambda created, updated: (created > begin) & (created <= end))

    def get_updated_rows(self) -> pa.RecordBatchReader:
        """Rows created by the older version or before, updated after it and still live."""
        begin, end = self._begin.version, self._end.version
        return self._rows(lambda created, updated: (created <= begin) & (updated > begin) & (updated <= end))

    def get_deleted_row_ids(self) -> pa.RecordBatchReader:
        """Row ids live at the older version and gone at the newer one, as a `_rowid` column."""
        if not self._begin.has_stable_row_ids:
            raise ValueError("Invalid user input: deleted row ids require stable row ids, "
                             f"version {self._begin.version} does not use them")
        with native():
            before = self._begin.to_table(columns=[], with_row_id=True).column("_rowid")
            after = self._end.to_table(columns=[], with_row_id=True).column("_rowid")
        live = set(after.to_pylist())
        deleted = pa.array([row for row in before.to_pylist() if row not in live], pa.uint64())
        schema = pa.schema([pa.field("_rowid", pa.uint64())])
        return pa.RecordBatchReader.from_batches(schema, [pa.record_batch([deleted], schema=schema)])

    def _rows(self, keep) -> pa.RecordBatchReader:
        end = self._end
        names = list(end.schema.names)
        with native():
            table = end.to_table(columns=names + list(_VERSION_COLUMNS), with_row_id=True)
        created = table.column("_row_created_at_version").to_numpy()
        updated = table.column("_row_last_updated_at_version").to_numpy()
        table = table.filter(pa.array(keep(created, updated)))
        table = table.select(names + ["_rowid", *_VERSION_COLUMNS])
        return pa.RecordBatchReader.from_batches(table.schema, table.to_batches())


def _missing_manifest(uri: str, version: int) -> RuntimeError:
    """Lance's checkout_version error for a version with no manifest, with the object-store path it names."""
    import os

    path = os.path.abspath(uri).lstrip("/") if "://" not in uri else uri.split("://", 1)[1].split("/", 1)[-1]
    manifest = f"{path}/_versions/{version}.manifest"
    return RuntimeError(f"Dataset at path {manifest} was not found: Not found: {manifest}")


class Lance15Delta(DatasetDelta):
    """A delta as Lance 15 resolves it (dataset/delta.rs): a version range checked when it is read, not
    when it is made. Version 0 is the empty snapshot. Row changes need stable row ids at each nonzero end
    (the begin only when it differs from the end); deleted row ids need them at both ends and an ordered
    range."""

    def __init__(self, base, begin: int, end: int):  # noqa: super().__init__ takes datasets, not versions
        self._base, self._begin_version, self._end_version = base, begin, end

    def _existing(self) -> set:
        from nanolance import _nanolance

        with native():
            return {int(v["version"]) for v in _nanolance._ds_versions(self._base._uri)}

    def _checkout(self, version: int):
        from nanolance.lance.dataset import LanceDataset

        if version == self._base.version:
            return self._base
        if version not in self._existing():
            raise _missing_manifest(self._base._uri, version)
        return LanceDataset(self._base._uri, version=version, storage_options=self._base._storage_options)

    def list_transactions(self) -> List:
        existing = self._existing()
        transactions = []
        for version in range(self._begin_version + 1, self._end_version + 1):
            if version not in existing:
                raise ValueError(f"Version not found error: Can not find version {version}, "
                                 "please check if it has been cleanup.")
            transaction = self._base.read_transaction(version)
            if transaction is not None:
                transactions.append(transaction)
        return transactions

    def get_inserted_rows(self) -> pa.RecordBatchReader:
        begin, end = self._begin_version, self._end_version
        return self._scan(lambda created, updated: (created > begin) & (created <= end))

    def get_updated_rows(self) -> pa.RecordBatchReader:
        begin, end = self._begin_version, self._end_version
        return self._scan(lambda created, updated: (created <= begin) & (updated > begin) & (updated <= end))

    def _scan(self, keep) -> pa.RecordBatchReader:
        begin, end = self._begin_version, self._end_version
        dataset = self._base if end == 0 or end == self._base.version else self._checkout(end)
        if begin not in (0, end) and not self._checkout(begin).has_stable_row_ids:
            raise ValueError(f"Invalid user input: row changes require stable row ids, version {begin} does not use them")
        if end != 0 and not dataset.has_stable_row_ids:
            raise ValueError(f"Invalid user input: row changes require stable row ids, version {end} does not use them")
        self._end = dataset
        return self._rows(keep)

    def get_deleted_row_ids(self) -> pa.RecordBatchReader:
        begin, end = self._begin_version, self._end_version
        if begin > end:
            raise ValueError(f"Invalid user input: begin version {begin} is newer than end version {end}")
        if begin == 0:
            schema = pa.schema([pa.field("_rowid", pa.uint64())])
            return pa.RecordBatchReader.from_batches(schema, [])
        endpoints = [self._checkout(begin), self._checkout(end)]
        for endpoint in endpoints:
            if not endpoint.has_stable_row_ids:
                raise ValueError("Invalid user input: deleted row ids require stable row ids, "
                                 f"version {endpoint.version} does not use them")
        self._begin, self._end = endpoints
        return super().get_deleted_row_ids()


def lance15_range(current: int, compared_against, begin_version, end_version):
    """The (begin, end) Lance 15's DatasetDeltaBuilder resolves, or its error: every argument that is not
    None counts, version 0 included."""
    if compared_against is not None and (begin_version is not None or end_version is not None):
        raise ValueError("Invalid user input: Cannot combine compared_against_version with explicit begin/end "
                         "versions or dates")
    if compared_against is not None:
        return (compared_against, current) if current > compared_against else (current, compared_against)
    if begin_version is not None and end_version is not None:
        return begin_version, end_version
    if begin_version is not None or end_version is not None:
        raise ValueError("Invalid user input: Must specify both with_begin_version and with_end_version")
    raise ValueError("Invalid user input: Must specify either compared_against_version or both with_begin_version "
                     "and with_end_version")
