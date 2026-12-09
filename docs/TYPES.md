# Types

Every Arrow type either round-trips or is refused by `write_batch` with a message; nothing is written that
nanolance or Lance cannot read back.

| Arrow type | |
|---|---|
| `int8`..`int64`, `uint8`..`uint64`, `float16`, `float`, `double`, `bool` | round-trips |
| `utf8`, `large_utf8`, `binary`, `large_binary`, `fixed_size_binary(N)` | round-trips |
| `timestamp` (with or without an IANA time zone), `date32/64`, `time32/64`, `duration`, `decimal128/256` | round-trips |
| `struct` (any depth, null structs included), `list`, `large_list`, `map`, `fixed_size_list` | round-trips, with null and empty lists and null items at any level |
| `null` | round-trips (Lance's all-null page), at the top level and as a child of a list or struct: `list<null>`, `large_list<null>`, `list<list<null>>`, `struct<a: null, ...>` (at any depth, with null structs and null rows), `list<struct<a: null, b: utf8>>`, `struct<l: list<null>>` and `map<utf8, null>`, with null rows, empty lists and lists of nulls, whole, by row range and by take. The null-typed pages are Lance's constant pages with the repetition and definition levels of the layers above, as pylance 12 writes them (`bindings/python/tests/test_null_children_write.py`, `tests/file/test_null_children_write.cpp`). Pylance 12 refuses to write a struct with a null row and a null child, so those shapes are checked by the round trip alone |
| `lance.blob.v2` | external references written, with null rows (page layout as pylance's, `test_blob_kinds.py`); inline, packed, dedicated and external blobs read, in dataset and standalone files; legacy `lance-encoding:blob` columns read from 2.1 files |
| Arrow `dictionary` with an integer index over a string, binary or fixed-width type, at the top level | round-trips, stored as Lance stores one (low-cardinality strings are dictionary-encoded on disk anyway) |
| Arrow `dictionary` inside a `struct` or `list` | read with any integer index over string or binary values; written only with int32 indices (`writing it is not supported unless its indices are int32`). Other dictionary shapes are refused: cast to the value type |
| `list`, `large_list` or `map` under a `fixed_size_list` of structs | round-trips at format 2.2, with nulls at every level, whole, by row range and by take; pylance 12 reads it back (`test_fsl_struct_list_write.py`) |
| `fixed_size_list` of `fixed_size_list` of fixed-width items, at the top level | round-trips, with null rows, inner lists and leaves, whole, by take and by row range; written as pylance 12 writes it: mini-block under 256 bytes of leaves, FullZip from 256 bytes (`test_fsl_of_fsl_wide_layout_matches_pylance`). Pylance's FullZip pages are read too (`test_fsl_of_fsl_fullzip_read.py`); a pylance page with no nulls at all is refused by name, since pylance cannot read that page either. Under a struct or list: written refused (`a fixed_size_list of fixed_size_list under a struct or list is read but not written yet`) |
| `struct` marked `lance-encoding:packed` | read in 2.1 and 2.2 files when its children are fixed-width or variable-width (`utf8`, `large_utf8`, `binary`, `large_binary`), at the top level or under a list; a packed struct inside another struct or under a map, and a packed child that is null under a list, are refused by name; written refused (`a packed struct is read but not written yet`) |
| `timestamp` with a UTC-offset zone (`+05:30`) | refused: Lance supports IANA names only |
| `fixed_size_list` of a `list`, `large_list` or `map` | refused by name (`fixed_size_list of '+l' is not supported`): pylance 12 refuses the type too, and nanolance used to write a file neither reader could open |
| `fixed_size_list` with null elements inside valid rows, at the top level or under a list or struct | round-trips, with nulls at every level, whole, by take and by row range. At the top level the page layout is pylance's (mini-block with element validity under 256 bytes, FullZip from 256 bytes; `test_writer_tail.py` compares it with pylance's file); under a list the page layout can differ from pylance's (the rep/def encoding, and where pages are cut), and both readers still read it back equal |

Nulls are stored in every column kind. Files in formats 2.0 to 2.3 are read; nanolance writes 2.2.
