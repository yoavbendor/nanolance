# SPDX-License-Identifier: Apache-2.0
# Copyright (c) 2026 Yoav Bendor
# Derived from pylance's python/python/lance/sampler.py (Copyright The Lance Authors, Apache-2.0,
# https://github.com/lance-format/lance), kept close to it so the same seeds draw the same rows;
# modified to run on nanolance's dataset API. See NOTICE.
"""``lance.sampler``: sampling and sharded batch readers, with pylance's API and output.

The same seeds, parameters and dataset give the same rows and batches as pylance's module: the
random draws are made in the same order (``numpy.random`` for ``maybe_sample``, ``random`` for the
shuffles, a seeded ``random.seed(seed + epoch)`` per epoch), and the batch cutting follows pylance.
"""

from __future__ import annotations

import gc
import math
import random
import warnings
from abc import ABC, abstractmethod
from dataclasses import dataclass, field
from heapq import heappush, heappushpop
from pathlib import Path
from typing import TYPE_CHECKING, Dict, Generic, Iterable, List, Optional, TypeVar, Union

import pyarrow as pa
import pyarrow.compute as pc

from nanolance.lance.dataset import LanceDataset
from nanolance.lance.dataset import dataset as _open_dataset
from nanolance.lance.dependencies import numpy as np
from nanolance.lance.log import LOGGER

if TYPE_CHECKING:
    from collections.abc import Generator

__all__ = [
    "maybe_sample",
    "Sampler",
    "FragmentSampler",
    "FullScanSampler",
    "ShardedFragmentSampler",
    "ShardedBatchSampler",
]


def _lance15() -> bool:
    """Whether the profile is Lance 15's (``nanolance.set_compat``): pylance 15 rewrote ``maybe_sample``'s
    strata, its filtered batching and its small-sample draw, seeds the shuffles with ``seed + epoch``, and
    validates ``ShardedFixedBatchSampler``; the same seed then draws other rows than pylance 12's does."""
    import nanolance

    return nanolance.get_compat() == "lance15"


def _efficient_sample_lance15(
    dataset: LanceDataset,
    n: int,
    columns: Optional[Union[List[str], Dict[str, str]]],
    batch_size: int,
    max_takes: int,
) -> Generator[pa.RecordBatch, None, None]:
    """pylance 15's: ``max_takes`` strata, each sampled in proportion to its size (the counts add up to
    exactly ``n``), the reads of one output batch coalesced into takes of at most 8192 rows."""
    indices: list[int] = []

    def load_batch() -> pa.RecordBatch:
        buf: list[pa.RecordBatch] = []
        for start in range(0, len(indices), 8192):
            buf.extend(dataset.take(indices[start : start + 8192], columns=columns).to_batches())
        indices.clear()
        return pa.Table.from_batches(buf).combine_chunks().to_batches()[0]

    total_records = len(dataset)
    assert total_records > n
    chunk_size = math.ceil(total_records / max_takes)

    for idx, i in enumerate(range(0, total_records, chunk_size)):
        end = min(i + chunk_size, total_records)
        local_size = end - i
        local_sample_size = n * end // total_records - n * i // total_records
        if local_sample_size == 0:
            continue
        if local_sample_size < local_size:
            offset = i + np.random.randint(0, local_size - local_sample_size + 1, dtype=np.int64)
        else:
            offset = i
        indices.extend(range(offset, offset + local_sample_size))
        if idx % 50 == 0:
            LOGGER.info("Sampled at offset=%s, len=%s", offset, local_sample_size)
        if len(indices) >= batch_size:
            yield load_batch()
    if indices:
        yield load_batch()


def _efficient_sample(
    dataset: LanceDataset,
    n: int,
    columns: Optional[Union[List[str], Dict[str, str]]],
    batch_size: int,
    max_takes: int,
) -> Generator[pa.RecordBatch, None, None]:
    """Sample ``n`` rows with ``max_takes`` random reads, one random row from each chunk of the dataset."""
    if _lance15():
        yield from _efficient_sample_lance15(dataset, n, columns, batch_size, max_takes)
        return
    buf: list[pa.RecordBatch] = []
    total_records = len(dataset)
    assert total_records > n
    chunk_size = total_records // max_takes
    chunk_sample_size = n // max_takes

    num_sampled = 0

    for idx, i in enumerate(range(0, total_records, chunk_size)):
        # Stop once enough rows are sampled (a remainder of the division can make one chunk too many).
        if num_sampled >= n:
            break
        num_sampled += chunk_sample_size

        # The last chunk may hold fewer rows than a full one.
        local_size = min(chunk_size, total_records - i)
        local_sample_size = min(chunk_sample_size, local_size)

        if local_sample_size < local_size:
            # Random start within the chunk, when there is room for one.
            offset = i + np.random.randint(0, local_size - local_sample_size)
        else:
            offset = i

        buf.extend(
            dataset.take(
                list(range(offset, offset + local_sample_size)),
                columns=columns,
            ).to_batches()
        )
        if idx % 50 == 0:
            LOGGER.info("Sampled at offset=%s, len=%s", offset, chunk_sample_size)
        if sum(len(b) for b in buf) >= batch_size:
            tbl = pa.Table.from_batches(buf)
            buf.clear()
            tbl = tbl.combine_chunks()
            yield tbl.to_batches()[0]
            del tbl
    if buf:
        tbl = pa.Table.from_batches(buf).combine_chunks()
        yield tbl.to_batches()[0]
        del tbl


def _filtered_efficient_sample(
    dataset: LanceDataset,
    n: int,
    columns: List[str],
    batch_size: int,
    target_takes: int,
    filter: str,
) -> Generator[pa.RecordBatch, None, None]:
    """Sample ``n`` rows that pass ``filter`` by reading the dataset in shards, in random order.

    Only ``<column> is not null`` is evaluated (in memory); other filters raise NotImplementedError.
    """
    if _lance15():
        yield from _filtered_efficient_sample_lance15(dataset, n, columns, batch_size, target_takes, filter)
        return
    total_records = len(dataset)
    shard_size = math.ceil(n / target_takes)
    num_shards = math.ceil(total_records / shard_size)

    shards = list(range(num_shards))
    random.shuffle(shards)

    tables = []
    remaining_rows = n
    remaining_in_batch = min(batch_size, n)
    for shard in shards:
        start = shard * shard_size
        end = min(start + shard_size, total_records)
        table = dataset.to_table(
            columns=columns,
            offset=start,
            limit=(end - start),
            batch_size=shard_size,
        )
        if len(columns) == 1 and filter.lower() == f"{columns[0]} is not null".lower():
            table = pc.drop_null(table)
        elif filter is not None:
            raise NotImplementedError(f"Can't yet run filter <{filter}> in-memory")
        if table.num_rows > 0:
            if table.num_rows > remaining_rows:
                table = table.slice(0, remaining_rows)
            tables.append(table)
            remaining_rows -= table.num_rows
            remaining_in_batch = remaining_in_batch - table.num_rows
            if remaining_in_batch <= 0:
                combined = pa.concat_tables(tables).combine_chunks()
                batch = combined.slice(0, batch_size).to_batches()[0]
                yield batch
                remaining_in_batch = min(batch_size, remaining_rows)
                if len(combined) > batch_size:
                    leftover = combined.slice(batch_size)
                    tables = [leftover]
                    remaining_in_batch -= len(leftover)
                else:
                    tables = []
            if remaining_rows <= 0:
                break


def _filtered_efficient_sample_lance15(
    dataset: LanceDataset,
    n: int,
    columns: List[str],
    batch_size: int,
    target_takes: int,
    filter: str,
) -> Generator[pa.RecordBatch, None, None]:
    """pylance 15's: the same shards in the same random order, cut into batches of exactly ``batch_size``
    rows (the last one shorter), where pylance 12 could yield a longer one."""
    if n == 0:
        return
    total_records = len(dataset)
    shard_size = math.ceil(n / target_takes)
    num_shards = math.ceil(total_records / shard_size)
    shards = list(range(num_shards))
    random.shuffle(shards)

    tables = []
    remaining_rows = n
    buffered_rows = 0
    for shard in shards:
        start = shard * shard_size
        end = min(start + shard_size, total_records)
        table = dataset.to_table(columns=columns, offset=start, limit=(end - start), batch_size=shard_size)
        if len(columns) == 1 and filter.lower() == f"{columns[0]} is not null".lower():
            table = pc.drop_null(table)
        elif filter is not None:
            raise NotImplementedError(f"Can't yet run filter <{filter}> in-memory")
        if table.num_rows > 0:
            if table.num_rows > remaining_rows:
                table = table.slice(0, remaining_rows)
            tables.append(table)
            remaining_rows -= table.num_rows
            buffered_rows += table.num_rows
            if buffered_rows >= batch_size:
                combined = pa.concat_tables(tables).combine_chunks()
                full_batch_rows = buffered_rows // batch_size * batch_size
                yield from combined.slice(0, full_batch_rows).to_batches(max_chunksize=batch_size)
                buffered_rows -= full_batch_rows
                tables = [combined.slice(full_batch_rows)] if buffered_rows else []
            if remaining_rows <= 0:
                break
    if buffered_rows:
        yield from pa.concat_tables(tables).combine_chunks().to_batches(max_chunksize=batch_size)


def _choose(population: int, n: int):
    """``n`` distinct row offsets below ``population``, drawn as the profile's pylance draws them: pylance 12
    with ``numpy.random.choice``, pylance 15 with Floyd's algorithm and a shuffle."""
    if not _lance15():
        return np.random.choice(population, n, replace=False)
    selected = set()
    choices = []
    for upper in range(population - n, population):
        candidate = int(np.random.randint(0, upper + 1, dtype=np.int64))
        index = upper if candidate in selected else candidate
        selected.add(index)
        choices.append(index)
    np.random.shuffle(choices)
    return choices


def maybe_sample(
    dataset: Union[str, Path, LanceDataset],
    n: int,
    columns: Union[list[str], str],
    batch_size: int = 10240,
    max_takes: int = 2048,
    filt: Optional[str] = None,
) -> Generator[pa.RecordBatch, None, None]:
    """Sample ``n`` rows of ``dataset`` and yield them as RecordBatches of ``batch_size`` rows.

    ``max_takes`` bounds the number of random reads. ``filt`` (only ``<column> is not null`` is
    supported) samples among the matching rows. With ``n`` at least the dataset's length, every row
    is yielded in order.
    """
    if n < 0 and _lance15():
        raise ValueError(f"n must be non-negative, got {n}")
    if isinstance(dataset, (str, Path)):
        dataset = _open_dataset(dataset)

    if isinstance(columns, str):
        columns = [columns]

    if n >= len(dataset):
        # Not enough rows to sample from: scan all of them.
        yield from dataset.to_batches(
            columns=columns, batch_size=batch_size, filter=filt
        )
    elif filt is not None:
        yield from _filtered_efficient_sample(
            dataset, n, columns, batch_size, max_takes, filt
        )
    elif n > max_takes:
        yield from _efficient_sample(dataset, n, columns, batch_size, max_takes)
    else:
        choices = _choose(len(dataset), n)
        idx = 0
        while idx < len(choices):
            end = min(idx + batch_size, len(choices))
            tbl = dataset.take(choices[idx:end], columns=columns).combine_chunks()
            yield tbl.to_batches()[0]
            idx += batch_size


T = TypeVar("T")


@dataclass(order=True)
class PrioritizedItem(Generic[T]):
    priority: int
    item: T = field(compare=False)


def reservoir_sampling(stream: Iterable[T], k: int) -> list[T]:
    """Keep a uniform random sample of ``k`` items from ``stream`` (one pass, bounded memory)."""
    rng = np.random.default_rng()
    heap = []
    for idx, item in enumerate(stream):
        entry = PrioritizedItem(rng.integers(0, k * 2), item)
        if len(heap) < k:
            heappush(heap, entry)
        else:
            vic = heappushpop(heap, entry)
            del vic
        if idx % 10240 == 0:
            LOGGER.info("Force Python GC")
            gc.collect()
    samples = [i.item for i in heap]
    del heap
    return samples


class Sampler(ABC):
    """Sampler over LanceDataset.

    To implement a new `Sampler`, you can implement the `__call__` method to yield
    a `pyarrow.RecordBatch`.
    """

    @abstractmethod
    def __call__(
        self,
        ds: LanceDataset,
        *args,
        batch_size: int = 128,
        columns: Optional[Union[List[str], Dict[str, str]]] = None,
        filter: Optional[str] = None,
        batch_readahead: int = 16,
        with_row_id: bool = False,
        **kwargs,
    ) -> Generator[pa.RecordBatch, None, None]:
        """A generator to yield `pyarrow.RecordBatch` from the dataset."""
        pass


class FragmentSampler(Sampler):
    """Sampling over Fragments.

    To implement a new `FragmentSampler`, you can implement the `iter_fragments` method
    to yield fragments in desired order.
    """

    def __call__(
        self,
        dataset: LanceDataset,
        *args,
        batch_size: int = 128,
        columns: Optional[Union[List[str], Dict[str, str]]] = None,
        filter: Optional[str] = None,
        batch_readahead: int = 16,
        with_row_id: bool = False,
        **kwargs,
    ) -> Generator[pa.RecordBatch, None, None]:
        fragments = self.iter_fragments(dataset, *args, **kwargs)
        scanner = dataset.scanner(
            batch_size=batch_size,
            columns=columns,
            filter=filter,
            with_row_id=with_row_id,
            batch_readahead=batch_readahead,
            fragments=list(fragments),
        )
        yield from scanner.to_batches()

    @abstractmethod
    def iter_fragments(self, ds: LanceDataset, *args, **kwargs) -> Generator[object, None, None]:
        """Iterate over data fragments."""
        pass


class FullScanSampler(FragmentSampler):
    """Default Sampler, which scan the entire dataset sequentially."""

    def iter_fragments(self, dataset: LanceDataset, **kwargs) -> Generator[object, None, None]:
        for fragment in dataset.get_fragments():
            yield fragment


class ShardedFragmentSampler(FragmentSampler):
    """Sharded fragments by rank and world_size.

    Each rank / process will process a subset of the fragments.
    It yields batches from ``ds.fragments[rank::world_size]``.

    This sampler is more efficient than `ShardedBatchSampler` when the dataset is large.

    Parameters
    ----------
    rank : int
        The rank of the process in the distributed cluster.
    world_size : int
        The total number of processes in the distributed cluster.
    randomize : bool
        If set true, randomize
    seed : int
        The random seed to use when randomize is set true.
    """

    def __init__(self, rank: int, world_size: int, randomize: bool = False, seed: int = 0):
        super().__init__()

        self._rank = rank
        self._world_size = world_size
        self._randomize = randomize
        self._seed = seed
        self._epoch = 0

    def set_epoch(self, epoch: int):
        self._epoch = epoch

    @staticmethod
    def from_torch(randomize: bool = False, seed: int = 0) -> ShardedFragmentSampler:
        """Use from a PyTorch distributed environment.

        Automatically infer `rank` and `world_size` from :mod:`torch.distributed`.
        """
        import torch

        rank = torch.distributed.get_rank()
        world_size = torch.distributed.get_world_size()
        return ShardedFragmentSampler(rank, world_size, randomize=randomize, seed=seed)

    def iter_fragments(self, dataset: LanceDataset, **kwargs) -> Generator[object, None, None]:
        fragments = dataset.get_fragments()
        if self._randomize:
            random.seed(self._seed + self._epoch if _lance15() else self._seed)
            random.shuffle(fragments)
        for idx in range(self._rank, len(fragments), self._world_size):
            yield fragments[idx]


class ShardedBatchSampler(Sampler):
    """Sharded batch sampler.

    Each rank / process will process a subset of the batches.

    The input is subdivided into batches (of size `batch_size`).  Each rank / process
    takes every Nth batch (where N is the world size).  The order in which batches
    are loaded is randomized.

    When there is no filter then each process only needs to load the rows assigned to
    it but this process is still slightly less efficient than ShardedFragmentSampler
    since it requires loading rows by range instead of loading all rows for a
    given fragment.

    If there is a filter then we cannot divide the row ids ahead of time.  Instead,
    each process will load the entire filtered dataset and discard the rows that are
    not assigned to it.  The resulting stream is then randomized via a reservoir
    sampler.  This does not perfectly randomize the stream but it should generate
    a stream that is random enough for many use cases.
    """

    def __init__(self, rank: int, world_size: int, randomize: bool = False, seed: int = 0):
        self._rank = rank
        self._world_size = world_size
        self._randomize = randomize
        self._seed = seed
        self._epoch = 0

    def __len__(self):
        return self._len

    def set_epoch(self, epoch: int):
        self._epoch = epoch

    @staticmethod
    def from_torch(randomize: bool = False, seed: int = 0) -> ShardedBatchSampler:
        """Use it from a PyTorch distributed environment.

        Automatically infer `rank` and `world_size` from `torch.distributed`.
        """
        import torch

        rank = torch.distributed.get_rank()
        world_size = torch.distributed.get_world_size()
        return ShardedBatchSampler(rank, world_size, randomize=randomize, seed=seed)

    # Performs a filtered scan of the dataset and then throws away all but the Nth
    # rows (where N is the world size)
    def _shard_scan(
        self,
        dataset: LanceDataset,
        batch_size: int,
        columns: Optional[Union[List[str], Dict[str, str]]],
        batch_readahead: int,
        filter: str,
    ) -> Generator[pa.RecordBatch, None, None]:
        lance15 = _lance15()
        accumulated_batches = []
        rows_accumulated = 0
        rows_to_skip = self._rank
        for batch in dataset.scanner(
            columns=columns,
            batch_readahead=batch_readahead,
            filter=filter,
            scan_in_order=True,
        ).to_batches():
            if lance15 and rows_to_skip >= batch.num_rows:
                # pylance 15: this batch ends before this rank's next row
                rows_to_skip -= batch.num_rows
                continue
            batch = batch.slice(rows_to_skip, batch.num_rows - rows_to_skip)
            # Take every Nth row
            indices = list(range(0, batch.num_rows, self._world_size))
            rows_to_skip = (
                self._world_size - (batch.num_rows % self._world_size)
            ) % self._world_size
            batch = batch.take(indices)

            # Add to our collection
            rows_accumulated += batch.num_rows
            accumulated_batches.append(batch)

            # If we have enough to generate 1 or more batches then do so
            if rows_accumulated > batch_size:
                big_batch = (
                    pa.Table.from_batches(accumulated_batches)
                    .combine_chunks()
                    .to_batches()[0]
                )
                accumulated_batches = []
                while big_batch.num_rows > batch_size:
                    next_batch = big_batch.slice(0, batch_size)
                    big_batch = big_batch.slice(batch_size)
                    yield next_batch
                rows_accumulated = big_batch.num_rows
                if big_batch.num_rows > 0:
                    accumulated_batches.append(big_batch)
        # deliver any batches left over, they will be <= batch
        # size but that is ok because we are done (pylance 15: none when nothing is left)
        if lance15 and not accumulated_batches:
            return
        last_batch = (
            pa.Table.from_batches(accumulated_batches).combine_chunks().to_batches()[0]
        )
        yield last_batch

    def _sample_filtered(
        self,
        dataset: LanceDataset,
        batch_size: int,
        columns: Optional[Union[List[str], Dict[str, str]]],
        batch_readahead: int,
        filter: str,
    ) -> Generator[pa.RecordBatch, None, None]:
        shard_scan = self._shard_scan(
            dataset, batch_size, columns, batch_readahead, filter
        )
        if not self._randomize:
            yield from shard_scan

        random.seed(self._seed + self._epoch)
        heap = []
        # Randomize the incoming batches with a bounded heap, in the style of reservoir sampling
        # (not a full shuffle, so the input is never buffered whole). Up to k batches are kept,
        # k * batch_size rows: 256 batches with the default batch size is 32Ki rows.
        k = 256
        for batch in shard_scan:
            priority = random.randint(0, k * 2 - 1)
            entry = PrioritizedItem(priority, batch)
            if len(heap) < k:
                heappush(heap, entry)
            else:
                next_batch = heappushpop(heap, entry)
                yield next_batch.item
        for batch in heap:
            yield batch.item

    def _sample_all(
        self,
        dataset: LanceDataset,
        batch_size: int,
        columns: Optional[List[str]],
        batch_readahead: int,
    ) -> Generator[pa.RecordBatch, None, None]:
        total = dataset.count_rows()

        def _gen_ranges():
            for start in range(
                self._rank * batch_size,
                total,
                self._world_size * batch_size,
            ):
                yield start, min(start + batch_size, total)

        ranges = list(_gen_ranges())
        if self._randomize:
            random.seed(self._seed + self._epoch if _lance15() else self._seed)
            random.shuffle(ranges)

        return dataset._ds.take_scan(
            ranges,
            columns=columns,
            batch_readahead=batch_readahead,
        )

    def __call__(
        self,
        dataset: LanceDataset,
        *args,
        batch_size: int = 128,
        columns: Optional[List[str]] = None,
        filter: Optional[str] = None,
        batch_readahead: int = 16,
        with_row_id: Optional[bool] = None,
        **kwargs,
    ) -> Generator[pa.RecordBatch, None, None]:
        if filter is None:
            if with_row_id is not None:
                warnings.warn(
                    "with_row_id is not supported for ShardedBatchSampler",
                )
            return self._sample_all(dataset, batch_size, columns, batch_readahead)
        else:
            return self._sample_filtered(
                dataset, batch_size, columns, batch_readahead, filter
            )


def _check_fixed_batch_arguments(rank: int, world_size: int, batch_size: int, total_num_rows: int) -> None:
    """pylance 15's checks of ShardedFixedBatchSampler's arguments (pylance 12 has none)."""
    if world_size <= 0:
        raise ValueError(f"world_size must be positive, got {world_size}")
    if not 0 <= rank < world_size:
        raise ValueError(f"rank must satisfy 0 <= rank < world_size ({world_size}), got {rank}")
    if total_num_rows < 0:
        raise ValueError(f"total_num_rows must be non-negative, got {total_num_rows}")
    if batch_size < 0 or (batch_size == 0 and total_num_rows > 0):
        raise ValueError(
            "batch_size must be non-negative for empty datasets and positive "
            f"otherwise, got batch_size={batch_size}, total_num_rows={total_num_rows}"
        )


class ShardedFixedBatchSampler(ShardedBatchSampler):
    """
    Sharded fixed batch sampler for distributed index-based batching.

    This sampler is designed for static datasets with a known total number of rows.
    It divides the dataset into consecutive index ranges (batches) and assigns each
    process (rank) a unique subset of these batches for efficient distributed loading.

    Features:
    - Requires `total_num_rows` and `batch_size` to be specified.
    - Each rank receives consecutive, non-overlapping index ranges.
    - Optionally randomizes the order of batches per epoch if `randomize=True`.
    - Suitable for integration with PyTorch DataLoader or similar frameworks.

    Example (total_num_rows=1000, world_size=4, batch_size=100):
    - Rank 0: [0-99], [100-199], [200-299]
    - Rank 1: [250-349], [350-449], [450-549]
    - Rank 2: [500-599], [600-699], [700-799]
    - Rank 3: [750-849], [850-949], [950-999]

    Parameters
    ----------
    rank : int
        The rank (process index) in the distributed cluster.
    world_size : int
        The total number of processes in the distributed cluster.
    randomize : bool, default False
        Whether to randomize the order of batches for each epoch.
    seed : int, default 0
        Random seed for reproducibility when randomize is enabled.
    batch_size : int, default 0
        The number of rows per batch.
    total_num_rows : int, default 0
        The total number of rows in the dataset.
    """

    def __init__(
        self,
        rank: int,
        world_size: int,
        randomize: bool = False,
        seed: int = 0,
        batch_size: int = 0,
        total_num_rows: int = 0,
    ):
        if _lance15():
            _check_fixed_batch_arguments(rank, world_size, batch_size, total_num_rows)
        super().__init__(rank, world_size, randomize, seed)
        self._total_num_rows = total_num_rows
        self._batch_size = batch_size
        self._len = self._compute_length()

    # The sampler here is mainly implemented with the hope that
    # the data of batch_size are all adjacent, so we don't want
    # to use filter to break this adjacent feature.
    def _compute_length(self):
        if self._batch_size == 0 and self._total_num_rows == 0:
            return 0
        per_rank = math.ceil(self._total_num_rows / self._world_size)
        if _lance15():
            # pylance 15: this rank's own batches, none for a rank past the end of the dataset
            start = min(self._rank * per_rank, self._total_num_rows)
            rows = min(start + per_rank, self._total_num_rows) - start
            return (rows + self._batch_size - 1) // self._batch_size
        return math.ceil(per_rank / self._batch_size)

    def __len__(self):
        return self._len

    def __iter__(self) -> Generator[List[int], None, None]:
        per_rank = math.ceil(self._total_num_rows / self._world_size)
        start = self._rank * per_rank
        end = min(start + per_rank, self._total_num_rows)

        batches = []
        current = start
        while current < end:
            batch_end = min(current + self._batch_size, end)
            batches.append(list(range(current, batch_end)))
            current = batch_end

        if self._randomize:
            random.seed(self._seed + self._epoch)
            random.shuffle(batches)

        yield from batches

    @staticmethod
    def from_torch(
        batch_size: int, total_num_rows: int, randomize: bool = False, seed: int = 0
    ) -> ShardedFixedBatchSampler:
        import torch

        rank = torch.distributed.get_rank()
        world_size = torch.distributed.get_world_size()
        return ShardedFixedBatchSampler(
            rank, world_size, randomize, seed, batch_size, total_num_rows
        )
