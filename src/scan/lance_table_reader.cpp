// SPDX-License-Identifier: Apache-2.0
// Copyright (c) 2026 Yoav Bendor

#include "base/utf8_path.hpp"
#include "nanolance/lance_table_reader.hpp"
#include "nanolance/base_paths.hpp"
#include "nanolance/row_ids.hpp"
#include "nanolance/roaring_bitmap.hpp"


#include "nanolance/blob_v2_external.hpp"
#include "nanolance/column_slice.hpp"
#include "nanolance/data_file_reader.hpp"
#include "nanolance/deletion_vector.hpp"
#include "nanolance/bool_bitpack.hpp"
#include "nanolance/buffer_pool.hpp"
#include "nanolance/arrow_slice.hpp"
#include "nanolance/expr.hpp"
#include "nanolance/lance_column_decoder.hpp"
#include "nanolance/lance_v20_decoder.hpp"
#include "nanolance/manifest_reader.hpp"
#include "nanolance/overlays.hpp"
#include "nanolance/page_layout.hpp"
#include "nanolance/parallel.hpp"
#include "nanolance/work_stats.hpp"
#include "nanolance/path_safety.hpp"
#include "nanolance/read_safety.hpp"
#include "nanolance/schema_mapper.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace nano_lance {
namespace {

/// Same lookup scoped to one parent, so a struct child named `id` does not resolve to a top-level
/// `id`. `parent_id` is -1 for top-level fields, matching LanceField::parent_id.
/// `occurrence` picks among siblings that share a name (a struct may have several children named "",
/// which Arrow allows and Lance writes): the k-th such sibling in the Arrow array is the k-th such field.
const LanceField* find_mapping_field_by_name_under(const LanceSchemaMapping& mapping, const char* name,
                                                   std::int32_t parent_id, std::size_t occurrence = 0) {
    if (name == nullptr) {
        return nullptr;
    }
    std::size_t seen = 0;
    for (const auto& field : mapping.fields) {
        if (field.parent_id == parent_id && field.name == name) {
            if (seen == occurrence) {
                return &field;
            }
            ++seen;
        }
    }
    return nullptr;
}

/// How many of the siblings before child `index` have the same name as it: its occurrence among them.
std::size_t same_name_occurrence(const ArrowSchema* parent, std::int64_t index) {
    std::size_t count = 0;
    for (std::int64_t j = 0; j < index; ++j) {
        if (parent->children[j] != nullptr && parent->children[index] != nullptr &&
            parent->children[j]->name != nullptr && parent->children[index]->name != nullptr &&
            std::strcmp(parent->children[j]->name, parent->children[index]->name) == 0) {
            ++count;
        }
    }
    return count;
}

const LanceField* find_mapping_field(const LanceSchemaMapping& mapping, std::int32_t id) {
    for (const auto& field : mapping.fields) {
        if (field.id == id) {
            return &field;
        }
    }
    return nullptr;
}

const pb::Field* find_descriptor_field(const pb::FileDescriptor& descriptor, const std::int32_t id) {
    for (const auto& field : descriptor.fields) {
        if (field.id == id) {
            return &field;
        }
    }
    return nullptr;
}

/// The file's own record of the dataset field the manifest lists `index`-th for it (`field_id`, named
/// `name`). Lance matches a data file's fields to the manifest's by position rather than by the ids the
/// file carries -- a file written alone (pylance's LanceFileWriter) numbers its fields from 0 -- so
/// the file's id is taken only when its name agrees; otherwise the position decides.
const pb::Field* on_disk_field(const pb::FileDescriptor& descriptor, const pb::DataFile& data_file, std::size_t index,
                               std::int32_t field_id, const std::string& name) {
    const auto* by_id = find_descriptor_field(descriptor, field_id);
    if (by_id != nullptr && by_id->name == name) {
        return by_id;
    }
    if (descriptor.fields.size() == data_file.fields.size() && index < descriptor.fields.size() &&
        descriptor.fields[index].name == name) {
        return &descriptor.fields[index];
    }
    return by_id;
}

bool set_schema_metadata(ArrowSchema& schema, const std::string& key, const std::string& value) {
    ArrowBuffer buffer;
    if (ArrowMetadataBuilderInit(&buffer, schema.metadata) != NANOARROW_OK) {
        return false;
    }
    if (ArrowMetadataBuilderSet(&buffer, ArrowCharView(key.c_str()), ArrowCharView(value.c_str())) != NANOARROW_OK) {
        ArrowBufferReset(&buffer);
        return false;
    }
    if (ArrowSchemaSetMetadata(&schema, reinterpret_cast<const char*>(buffer.data)) != NANOARROW_OK) {
        ArrowBufferReset(&buffer);
        return false;
    }
    ArrowBufferReset(&buffer);
    return true;
}

/// A Blob v2 column as `blob` asks for it (anything but Ingest), with pylance's types and metadata.
bool init_blob_schema(const LanceField& field, BlobHandling blob, ArrowSchema& schema, std::string& error) {
    ArrowSchemaInit(&schema);
    bool ok = true;
    if (lance_field_is_legacy_blob(field) && blob == BlobHandling::Descriptions) {
        // A legacy blob's description, as pylance gives it: where its bytes sit in the data file.
        ok = ArrowSchemaSetTypeStruct(&schema, 2) == NANOARROW_OK &&
             ArrowSchemaSetType(schema.children[0], NANOARROW_TYPE_UINT64) == NANOARROW_OK &&
             ArrowSchemaSetName(schema.children[0], "position") == NANOARROW_OK &&
             ArrowSchemaSetType(schema.children[1], NANOARROW_TYPE_UINT64) == NANOARROW_OK &&
             ArrowSchemaSetName(schema.children[1], "size") == NANOARROW_OK &&
             set_schema_metadata(schema, "lance-encoding:blob", "true") &&
             ArrowSchemaSetName(&schema, field.name.c_str()) == NANOARROW_OK;
        if (!ok) {
            error = "failed to build the schema of blob column " + field.name;
        }
        return ok;
    }
    if (blob == BlobHandling::Binary && lance_field_is_legacy_blob(field)) {
        ok = ArrowSchemaSetType(&schema, NANOARROW_TYPE_LARGE_BINARY) == NANOARROW_OK &&
             set_schema_metadata(schema, "lance-encoding:blob", "true") &&
             ArrowSchemaSetName(&schema, field.name.c_str()) == NANOARROW_OK;
        if (!ok) {
            error = "failed to build the schema of blob column " + field.name;
        }
        return ok;
    }
    if (blob == BlobHandling::Binary) {
        // The bytes, with what pylance leaves on the field once the extension is taken off.
        ok = ArrowSchemaSetType(&schema, NANOARROW_TYPE_LARGE_BINARY) == NANOARROW_OK &&
             set_schema_metadata(schema, "ARROW:extension:metadata", "");
    } else {
        struct Child {
            const char* name;
            ArrowType type;
        };
        std::vector<Child> children = {{"kind", NANOARROW_TYPE_UINT8},
                                       {"position", NANOARROW_TYPE_UINT64},
                                       {"size", NANOARROW_TYPE_UINT64},
                                       {"blob_id", NANOARROW_TYPE_UINT32},
                                       {"blob_uri", NANOARROW_TYPE_STRING}};
        if (blob == BlobHandling::Locations) {
            children.push_back({"file", NANOARROW_TYPE_STRING});
        }
        ok = ArrowSchemaSetTypeStruct(&schema, static_cast<int64_t>(children.size())) == NANOARROW_OK;
        for (std::size_t i = 0; ok && i < children.size(); ++i) {
            ok = ArrowSchemaSetType(schema.children[i], children[i].type) == NANOARROW_OK &&
                 ArrowSchemaSetName(schema.children[i], children[i].name) == NANOARROW_OK;
            schema.children[i]->flags &= ~ARROW_FLAG_NULLABLE;
        }
        ok = ok && set_schema_metadata(schema, "lance-encoding:packed", "true") &&
             set_schema_metadata(schema, "lance-encoding:blob", "true");
    }
    ok = ok && ArrowSchemaSetName(&schema, field.name.c_str()) == NANOARROW_OK;
    if (!ok) {
        error = "failed to build the schema of blob column " + field.name;
    }
    if (!field.nullable) {
        schema.flags &= ~ARROW_FLAG_NULLABLE;
    }
    return ok;
}

bool init_schema_from_field(const LanceField& field, const LanceSchemaMapping& mapping, ArrowSchema& schema,
                            std::string& error, BlobHandling blob = BlobHandling::Ingest) {
    if (blob != BlobHandling::Ingest && (field.extension_name == "lance.blob.v2" || lance_field_is_legacy_blob(field))) {
        return init_blob_schema(field, blob, schema, error);
    }
    ArrowSchemaInit(&schema);
    std::uint64_t fsl_items = 0;
    if (field.logical_type == "struct") {
        std::vector<const LanceField*> children;
        for (const auto& candidate : mapping.fields) {
            if (candidate.parent_id == field.id) {
                children.push_back(&candidate);
            }
        }
        if (children.empty()) {
            if (ArrowSchemaSetTypeStruct(&schema, 0) != NANOARROW_OK) {
                error = "failed to set struct type";
                return false;
            }
        } else if (ArrowSchemaAllocateChildren(&schema, static_cast<int64_t>(children.size())) != NANOARROW_OK) {
            error = "failed to allocate struct children";
            return false;
        }
        if (ArrowSchemaSetType(&schema, NANOARROW_TYPE_STRUCT) != NANOARROW_OK) {
            error = "failed to set struct type";
            return false;
        }
        for (std::size_t i = 0; i < children.size(); ++i) {
            if (!init_schema_from_field(*children[i], mapping, *schema.children[i], error, blob)) {
                return false;
            }
        }
    } else if (lance_logical_type_is_list(field.logical_type)) {
        // One child, the element field Lance's schema names "item".
        const LanceField* child = nullptr;
        for (const auto& candidate : mapping.fields) {
            if (candidate.parent_id == field.id) {
                if (child != nullptr) {
                    error = "list field " + field.name + " has more than one child";
                    return false;
                }
                child = &candidate;
            }
        }
        if (child == nullptr) {
            error = "list field " + field.name + " has no element field";
            return false;
        }
        const char* list_format = field.logical_type == "map"                          ? "+m"
                                  : lance_logical_type_is_large_list(field.logical_type) ? "+L"
                                                                                         : "+l";
        if (ArrowSchemaSetFormat(&schema, list_format) != NANOARROW_OK ||
            ArrowSchemaAllocateChildren(&schema, 1) != NANOARROW_OK) {
            error = "failed to build the list schema for " + field.name;
            return false;
        }
        if (!init_schema_from_field(*child, mapping, *schema.children[0], error, blob)) {
            return false;
        }
        if (field.logical_type == "map") {
            // Arrow's map is a list of non-nullable (key, value) structs with non-nullable keys;
            // nanoarrow refuses the schema otherwise. The data agrees: an entry is never null.
            ArrowSchema* entries = schema.children[0];
            if (entries->n_children != 2) {
                error = "map field " + field.name + " does not hold (key, value) entries";
                return false;
            }
            entries->flags &= ~ARROW_FLAG_NULLABLE;
            entries->children[0]->flags &= ~ARROW_FLAG_NULLABLE;
        }
    } else if (std::string element; lance_fixed_size_list_parts(field.logical_type, element, fsl_items) &&
                                    element == "struct") {
        // fixed_size_list<struct> (W1k4): this one does have a child field, the struct ("item"), whose fields
        // are the leaf columns.
        const LanceField* child = nullptr;
        for (const auto& candidate : mapping.fields) {
            if (candidate.parent_id == field.id) {
                child = &candidate;
                break;
            }
        }
        if (child == nullptr || fsl_items > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) ||
            ArrowSchemaSetTypeFixedSize(&schema, NANOARROW_TYPE_FIXED_SIZE_LIST, static_cast<std::int32_t>(fsl_items)) !=
                NANOARROW_OK) {
            error = "failed to build the fixed_size_list schema for " + field.name;
            return false;
        }
        ArrowSchemaRelease(schema.children[0]);
        if (!init_schema_from_field(*child, mapping, *schema.children[0], error, blob)) {
            return false;
        }
    } else if (std::string element; lance_fixed_size_list_parts(field.logical_type, element, fsl_items) &&
                                    element.rfind("fixed_size_list:", 0) == 0) {
        // fixed_size_list<fixed_size_list<T, a>, b> (W1a): the outer list's child is the inner list, made from
        // the element's logical type the same way as this one (its own child is T).
        std::uint64_t inner_items = 0;
        std::string inner_element;
        if (fsl_items > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) ||
            !lance_fixed_size_list_parts(element, inner_element, inner_items) ||
            ArrowSchemaSetTypeFixedSize(&schema, NANOARROW_TYPE_FIXED_SIZE_LIST, static_cast<std::int32_t>(fsl_items)) !=
                NANOARROW_OK) {
            error = "failed to build the fixed_size_list schema for " + field.name;
            return false;
        }
        ArrowSchemaRelease(schema.children[0]);
        LanceField inner = field;
        inner.logical_type = element;
        inner.name = "item";
        if (!init_schema_from_field(inner, mapping, *schema.children[0], error, blob)) {
            return false;
        }
    } else if (std::string element; lance_fixed_size_list_parts(field.logical_type, element, fsl_items)) {
        // Lance's schema has no child field for a fixed_size_list -- the element type lives in the
        // logical type string -- so the Arrow child is made up here, named "item" as Arrow and
        // pylance name it.
        std::string element_format;
        if (fsl_items > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()) ||
            !lance_arrow_format_for_logical_type(element, element_format, error) ||
            ArrowSchemaSetTypeFixedSize(&schema, NANOARROW_TYPE_FIXED_SIZE_LIST, static_cast<std::int32_t>(fsl_items)) !=
                NANOARROW_OK ||
            ArrowSchemaSetFormat(schema.children[0], element_format.c_str()) != NANOARROW_OK) {
            if (error.empty()) {
                error = "failed to build the fixed_size_list schema for " + field.name;
            }
            return false;
        }
        if (element == "lance.bfloat16" &&
            (!set_schema_metadata(*schema.children[0], "ARROW:extension:name", "lance.bfloat16") ||
             !set_schema_metadata(*schema.children[0], "ARROW:extension:metadata", ""))) {
            error = "failed to tag the bfloat16 element of " + field.name;
            return false;
        }
    } else if (!field.dictionary_index_format.empty()) {
        // An Arrow dictionary column: the indices' type, with the values' as its dictionary.
        if (ArrowSchemaSetFormat(&schema, field.dictionary_index_format.c_str()) != NANOARROW_OK ||
            ArrowSchemaAllocateDictionary(&schema) != NANOARROW_OK) {
            error = "failed to build the dictionary schema for " + field.name;
            return false;
        }
        ArrowSchemaInit(schema.dictionary);
        if (ArrowSchemaSetFormat(schema.dictionary, field.arrow_format.c_str()) != NANOARROW_OK) {
            error = "failed to set the dictionary value type of " + field.name;
            return false;
        }
        if (field.dictionary_ordered) {
            schema.flags |= ARROW_FLAG_DICTIONARY_ORDERED;
        }
    } else {
        if (ArrowSchemaSetFormat(&schema, field.arrow_format.c_str()) != NANOARROW_OK) {
            error = "failed to set schema format for " + field.name;
            return false;
        }
    }
    if (ArrowSchemaSetName(&schema, field.name.c_str()) != NANOARROW_OK) {
        error = "failed to set schema field name";
        return false;
    }
    // The schema says what the manifest says. Every field used to come back nullable, so a table read
    // from a dataset with a non-nullable column could not be appended to it again.
    if (!field.nullable) {
        schema.flags &= ~ARROW_FLAG_NULLABLE;
    }
    for (const auto& kv : field.metadata) {
        // How nanolance encoded a fragment's pages is not part of the schema a reader sees.
        if (kv.first == "nanolance:packing" || kv.first == "nanolance:const-value") {
            continue;
        }
        if (!set_schema_metadata(schema, kv.first, kv.second)) {
            error = "failed to set schema metadata";
            return false;
        }
    }
    return true;
}

/// The dataset's Arrow schema metadata (Manifest.schema_metadata) on the top-level schema.
bool set_dataset_schema_metadata(ArrowSchema& schema, const pb::Manifest& manifest, std::string& error) {
    if (manifest.schema_metadata.empty()) {
        return true;
    }
    ArrowBuffer buffer;
    if (ArrowMetadataBuilderInit(&buffer, schema.metadata) != NANOARROW_OK) {
        error = "failed to build schema metadata";
        return false;
    }
    for (const auto& [key, value] : manifest.schema_metadata) {
        ArrowStringView k{key.data(), static_cast<std::int64_t>(key.size())};
        ArrowStringView v{reinterpret_cast<const char*>(value.data()), static_cast<std::int64_t>(value.size())};
        if (ArrowMetadataBuilderSet(&buffer, k, v) != NANOARROW_OK) {
            ArrowBufferReset(&buffer);
            error = "failed to build schema metadata";
            return false;
        }
    }
    const bool ok = ArrowSchemaSetMetadata(&schema, reinterpret_cast<const char*>(buffer.data)) == NANOARROW_OK;
    ArrowBufferReset(&buffer);
    if (!ok) {
        error = "failed to set schema metadata";
    }
    return ok;
}

bool build_schema_from_mapping(const LanceSchemaMapping& mapping, ArrowSchema& schema, std::string& error,
                               BlobHandling blob = BlobHandling::Ingest) {
    std::vector<const LanceField*> roots;
    for (const auto& field : mapping.fields) {
        if (field.parent_id == -1) {
            roots.push_back(&field);
        }
    }
    if (roots.empty()) {
        error = "schema mapping has no root fields";
        return false;
    }
    if (roots.size() == 1U) {
        ArrowSchemaInit(&schema);
        if (ArrowSchemaAllocateChildren(&schema, 1) != NANOARROW_OK) {
            error = "failed to allocate root struct children";
            return false;
        }
        if (ArrowSchemaSetType(&schema, NANOARROW_TYPE_STRUCT) != NANOARROW_OK) {
            error = "failed to set root struct type";
            return false;
        }
        return init_schema_from_field(*roots[0], mapping, *schema.children[0], error, blob);
    }
    ArrowSchemaInit(&schema);
    if (ArrowSchemaAllocateChildren(&schema, static_cast<int64_t>(roots.size())) != NANOARROW_OK) {
        error = "failed to allocate root struct children";
        return false;
    }
    if (ArrowSchemaSetType(&schema, NANOARROW_TYPE_STRUCT) != NANOARROW_OK) {
        error = "failed to set root struct type";
        return false;
    }
    for (std::size_t i = 0; i < roots.size(); ++i) {
        if (!init_schema_from_field(*roots[i], mapping, *schema.children[i], error, blob)) {
            return false;
        }
    }
    return true;
}

bool append_fixed_raw(ArrowArray& array, const std::uint8_t* data, const std::size_t bytes_per_value,
                      const std::string& arrow_format, std::string& error) {
    const auto append_int = [&](std::int64_t v) { return ArrowArrayAppendInt(&array, v) == NANOARROW_OK; };
    const auto append_uint = [&](std::uint64_t v) {
        return ArrowArrayAppendUInt(&array, static_cast<std::int64_t>(v)) == NANOARROW_OK;
    };
    bool ok = false;
    if (arrow_format == "c") {
        ok = append_int(static_cast<std::int8_t>(data[0]));
    } else if (arrow_format == "C") {
        ok = append_uint(data[0]);
    } else if (arrow_format == "b") {
        ok = append_int(data[0] != 0 ? 1 : 0);
    } else if (arrow_format == "s") {
        std::int16_t v = 0;
        std::memcpy(&v, data, 2);
        ok = append_int(v);
    } else if (arrow_format == "S") {
        std::uint16_t v = 0;
        std::memcpy(&v, data, 2);
        ok = append_uint(v);
    } else if (arrow_format == "i") {
        std::int32_t v = 0;
        std::memcpy(&v, data, 4);
        ok = append_int(v);
    } else if (arrow_format == "I") {
        std::uint32_t v = 0;
        std::memcpy(&v, data, 4);
        ok = append_uint(v);
    } else if (arrow_format == "l") {
        std::int64_t v = 0;
        std::memcpy(&v, data, 8);
        ok = append_int(v);
    } else if (arrow_format == "L") {
        std::uint64_t v = 0;
        std::memcpy(&v, data, 8);
        ok = append_uint(v);
    } else if (arrow_format == "f") {
        float v = 0;
        std::memcpy(&v, data, 4);
        ok = ArrowArrayAppendDouble(&array, static_cast<double>(v)) == NANOARROW_OK;
    } else if (arrow_format == "g") {
        double v = 0;
        std::memcpy(&v, data, 8);
        ok = ArrowArrayAppendDouble(&array, v) == NANOARROW_OK;
    } else if (arrow_format.rfind("w:", 0) == 0) {
        ArrowBufferView view{};
        view.data.data = data;
        view.size_bytes = static_cast<int64_t>(bytes_per_value);
        ok = ArrowArrayAppendBytes(&array, view) == NANOARROW_OK;
    } else {
        error = "unsupported fixed arrow format: " + arrow_format;
        return false;
    }
    if (!ok) {
        error = "failed to append value of arrow format " + arrow_format;
        return false;
    }
    return true;
}

bool append_one_string(ArrowArray& array, std::string_view value, std::string& error) {
    if (ArrowArrayAppendString(&array, {value.data(), static_cast<int64_t>(value.size())}) != NANOARROW_OK) {
        error = "failed to append string value";
        return false;
    }
    return true;
}

bool append_string_at_row(ArrowArray& array, const VariableWidthColumnValues& column, const std::size_t row,
                          std::string& error) {
    const bool large = column.large;
    const auto offset_width = large ? 8U : 4U;
    if (column.offsets.size() < (row + 2U) * offset_width) {
        error = "string row offset out of range";
        return false;
    }
    std::int64_t start = 0;
    std::int64_t end = 0;
    const auto* off = column.offsets.data() + row * offset_width;
    if (large) {
        std::memcpy(&start, off, sizeof(start));
        std::memcpy(&end, off + 8U, sizeof(end));
    } else {
        std::int32_t s = 0;
        std::int32_t e = 0;
        std::memcpy(&s, off, sizeof(s));
        std::memcpy(&e, off + 4U, sizeof(e));
        start = s;
        end = e;
    }
    if (start < 0 || end < start || static_cast<std::size_t>(end) > column.data.size()) {
        error = "string bounds invalid";
        return false;
    }
    return append_one_string(array,
                             {reinterpret_cast<const char*>(column.data.data() + static_cast<std::size_t>(start)),
                              static_cast<std::size_t>(end - start)},
                             error);
}

bool append_null_binary(ArrowArray& array, std::string& error) {
    if (ArrowArrayAppendNull(&array, 1) != NANOARROW_OK) {
        error = "failed to append null binary";
        return false;
    }
    return true;
}

bool append_uint64_value(ArrowArray& array, const std::uint64_t value, std::string& error) {
    if (ArrowArrayAppendUInt(&array, value) != NANOARROW_OK) {
        error = "failed to append uint64";
        return false;
    }
    return true;
}

/// One Blob v2 row, in the shape the read asked for (see BlobHandling).
bool append_blob_v2_row(ArrowArray& array, const std::vector<std::uint8_t>& row_bytes,
                        const std::vector<std::string>* uri_dictionary, BlobHandling shape,
                        const std::filesystem::path& data_file, std::string& error, bool legacy = false) {
    BlobV2ExternalDescriptor descriptor{};
    if (!blob_v2_unpack_descriptor_row(row_bytes, descriptor, error)) {
        return false;
    }
    if (legacy) {
        // A legacy blob: (position, size) in the data file. Its description is just that; as bytes
        // or a handle, a non-zero position with no size is a null (Lance's own reading of v1).
        if (shape == BlobHandling::Descriptions) {
            if (!append_uint64_value(*array.children[0], descriptor.position, error) ||
                !append_uint64_value(*array.children[1], descriptor.size, error)) {
                return false;
            }
            if (ArrowArrayFinishElement(&array) != NANOARROW_OK) {
                error = "failed to finish blob struct element";
                return false;
            }
            return true;
        }
        if (descriptor.size == 0U && descriptor.position != 0U) {
            if (ArrowArrayAppendNull(&array, 1) != NANOARROW_OK) {
                error = "failed to append a null blob";
                return false;
            }
            return true;
        }
        if (shape == BlobHandling::Ingest) {
            shape = BlobHandling::Binary;
        }
    }
    // Dictionary-encoded rows carry an empty inline URI and a blob_id index into the dictionary.
    if (uri_dictionary != nullptr && !uri_dictionary->empty() && descriptor.blob_uri.empty() &&
        descriptor.kind == kBlobKindExternal) {
        if (descriptor.blob_id >= uri_dictionary->size()) {
            error = "blob_id out of range for URI dictionary";
            return false;
        }
        descriptor.blob_uri = (*uri_dictionary)[descriptor.blob_id];
        descriptor.blob_id = 0;
    }
    const auto read_bytes = [&](std::vector<std::uint8_t>& bytes) {
        BlobV2Location location;
        return blob_v2_locate(descriptor, data_file, location, error) &&
               blob_v2_read(location, 0, location.size, bytes, error);
    };
    const auto append_bytes = [&](ArrowArray& target, const std::vector<std::uint8_t>& bytes) {
        ArrowBufferView view{};
        view.data.data = bytes.data();
        view.size_bytes = static_cast<int64_t>(bytes.size());
        if (ArrowArrayAppendBytes(&target, view) != NANOARROW_OK) {
            error = "failed to append blob bytes";
            return false;
        }
        return true;
    };
    switch (shape) {
        case BlobHandling::Binary: {
            std::vector<std::uint8_t> bytes;
            return read_bytes(bytes) && append_bytes(array, bytes);
        }
        case BlobHandling::Descriptions:
        case BlobHandling::Locations: {
            // Locations give a handle's size as resolved: an external blob of recorded size 0 spans
            // its whole object (from its position), which only opening it can tell.
            BlobV2Location location;
            if (shape == BlobHandling::Locations && !blob_v2_locate(descriptor, data_file, location, error)) {
                return false;
            }
            const auto size = shape == BlobHandling::Locations ? location.size : descriptor.size;
            bool ok = append_uint64_value(*array.children[0], descriptor.kind, error) &&
                      append_uint64_value(*array.children[1], descriptor.position, error) &&
                      append_uint64_value(*array.children[2], size, error) &&
                      append_uint64_value(*array.children[3], descriptor.blob_id, error) &&
                      append_one_string(*array.children[4], descriptor.blob_uri, error);
            if (ok && shape == BlobHandling::Locations) {
                ok = append_one_string(*array.children[5], location.file, error);
            }
            break;
        }
        case BlobHandling::Ingest: {
            // Lance's logical shape, what a write takes back: `data` for a blob stored in the dataset
            // (inline, packed or dedicated, read from where it is), `uri` -- with its range, when it
            // has one -- for an external blob.
            auto* data = array.children[0];
            const bool ranged = array.n_children >= 4;
            bool ok = true;
            if (descriptor.kind == kBlobKindExternal) {
                const bool whole = descriptor.size == 0U && descriptor.position == 0U;
                ok = append_null_binary(*data, error) && append_one_string(*array.children[1], descriptor.blob_uri, error);
                if (ok && ranged && whole) {
                    ok = ArrowArrayAppendNull(array.children[2], 1) == NANOARROW_OK &&
                         ArrowArrayAppendNull(array.children[3], 1) == NANOARROW_OK;
                } else if (ok && ranged) {
                    ok = append_uint64_value(*array.children[2], descriptor.position, error) &&
                         append_uint64_value(*array.children[3], descriptor.size, error);
                }
            } else {
                std::vector<std::uint8_t> bytes;
                ok = read_bytes(bytes) && append_bytes(*data, bytes) &&
                     ArrowArrayAppendNull(array.children[1], 1) == NANOARROW_OK &&
                     (!ranged || (ArrowArrayAppendNull(array.children[2], 1) == NANOARROW_OK &&
                                  ArrowArrayAppendNull(array.children[3], 1) == NANOARROW_OK));
            }
            if (!ok) {
                if (error.empty()) {
                    error = "failed to append a blob";
                }
                return false;
            }
            break;
        }
    }
    if (ArrowArrayFinishElement(&array) != NANOARROW_OK) {
        error = "failed to finish blob struct element";
        return false;
    }
    return true;
}

bool append_column_value_at_row(const LanceField& field, const ColumnValues& values, const std::int64_t row,
                                const std::vector<std::string>* uri_dictionary, ArrowArray& array,
                                std::string& error, BlobHandling blob_shape = BlobHandling::Ingest) {
    const bool legacy_blob = lance_field_is_legacy_blob(field);
    if (field.extension_name == "lance.blob.v2" || (legacy_blob && values.kind == ColumnValues::Kind::BlobV2External)) {
        if (values.kind != ColumnValues::Kind::BlobV2External) {
            error = "expected blob v2 packed values for " + field.name;
            return false;
        }
        const auto& sizes = values.blob_v2.row_packed_sizes;
        if (row < 0 || static_cast<std::size_t>(row) >= sizes.size()) {
            error = "blob row index out of range";
            return false;
        }
        if (!values.validity.empty() &&
            ((values.validity[static_cast<std::size_t>(row) / 8U] >> (static_cast<std::size_t>(row) % 8U)) & 1U) == 0U) {
            if (ArrowArrayAppendNull(&array, 1) != NANOARROW_OK) {
                error = "failed to append a null blob";
                return false;
            }
            return true;
        }
        // Rows are appended in order: continue from the previous row's offset instead of summing
        // every earlier row's size again (which made a column of n blobs cost n^2).
        thread_local struct {
            const std::uint32_t* sizes = nullptr;
            const std::uint8_t* payload = nullptr;
            std::int64_t row = 0;
            std::size_t offset = 0;
        } cursor;
        if (cursor.sizes != sizes.data() || cursor.payload != values.blob_v2.packed_payload.data() ||
            cursor.row > row) {
            cursor.sizes = sizes.data();
            cursor.payload = values.blob_v2.packed_payload.data();
            cursor.row = 0;
            cursor.offset = 0;
        }
        for (; cursor.row < row; ++cursor.row) {
            cursor.offset += sizes[static_cast<std::size_t>(cursor.row)];
        }
        const std::size_t offset = cursor.offset;
        const auto row_size = sizes[static_cast<std::size_t>(row)];
        if (offset + row_size > values.blob_v2.packed_payload.size()) {
            error = "blob packed row out of range";
            return false;
        }
        const std::vector<std::uint8_t> row_bytes(
            values.blob_v2.packed_payload.begin() + static_cast<std::ptrdiff_t>(offset),
            values.blob_v2.packed_payload.begin() + static_cast<std::ptrdiff_t>(offset + row_size));
        return append_blob_v2_row(array, row_bytes, uri_dictionary, blob_shape, values.blob_v2.data_file, error,
                                  legacy_blob);
    }
    if (lance_field_is_variable_width(field.logical_type)) {
        return append_string_at_row(array, values.variable, static_cast<std::size_t>(row), error);
    }
    const auto width = lance_logical_type_value_bytes(field.logical_type);
    if (values.fixed.size() < (static_cast<std::size_t>(row) + 1U) * width) {
        error = "fixed column too short for row";
        return false;
    }
    return append_fixed_raw(array, values.fixed.data() + static_cast<std::size_t>(row) * width, width,
                            field.arrow_format, error);
}

// Fixed-width arrow format codes, resolved once per column to avoid per-row string comparisons.
// Covers every fixed-width type the writer can emit (the write/read parity principle): signed/unsigned
// ints 8..64, float/double, bool, and fixed-size-binary (width carried in ColumnPlan::width).
enum class FixedFmt { kI8, kU8, kI16, kU16, kI32, kU32, kI64, kU64, kF32, kF64, kBool, kFixedBinary, kUnsupported };

FixedFmt fixed_fmt_code(const std::string& arrow_format) {
    if (arrow_format == "c") return FixedFmt::kI8;
    if (arrow_format == "C") return FixedFmt::kU8;
    if (arrow_format == "s") return FixedFmt::kI16;
    if (arrow_format == "S") return FixedFmt::kU16;
    if (arrow_format == "i") return FixedFmt::kI32;
    if (arrow_format == "I") return FixedFmt::kU32;
    if (arrow_format == "l") return FixedFmt::kI64;
    if (arrow_format == "L") return FixedFmt::kU64;
    if (arrow_format == "f") return FixedFmt::kF32;
    if (arrow_format == "g") return FixedFmt::kF64;
    if (arrow_format == "b") return FixedFmt::kBool;
    if (arrow_format.rfind("w:", 0) == 0) return FixedFmt::kFixedBinary;
    return FixedFmt::kUnsupported;
}

bool append_fixed_fast(ArrowArray& array, const std::uint8_t* data, FixedFmt fmt, std::size_t width,
                       std::string& error) {
    switch (fmt) {
        case FixedFmt::kI8:
            return ArrowArrayAppendInt(&array, static_cast<std::int8_t>(data[0])) == NANOARROW_OK;
        case FixedFmt::kU8:
            return ArrowArrayAppendUInt(&array, data[0]) == NANOARROW_OK;
        case FixedFmt::kBool:
            return ArrowArrayAppendInt(&array, data[0] != 0 ? 1 : 0) == NANOARROW_OK;
        case FixedFmt::kI16: {
            std::int16_t v = 0;
            std::memcpy(&v, data, 2);
            return ArrowArrayAppendInt(&array, v) == NANOARROW_OK;
        }
        case FixedFmt::kU16: {
            std::uint16_t v = 0;
            std::memcpy(&v, data, 2);
            return ArrowArrayAppendUInt(&array, v) == NANOARROW_OK;
        }
        case FixedFmt::kI32: {
            std::int32_t v = 0;
            std::memcpy(&v, data, 4);
            return ArrowArrayAppendInt(&array, v) == NANOARROW_OK;
        }
        case FixedFmt::kU32: {
            std::uint32_t v = 0;
            std::memcpy(&v, data, 4);
            return ArrowArrayAppendUInt(&array, v) == NANOARROW_OK;
        }
        case FixedFmt::kI64: {
            std::int64_t v = 0;
            std::memcpy(&v, data, 8);
            return ArrowArrayAppendInt(&array, v) == NANOARROW_OK;
        }
        case FixedFmt::kU64: {
            std::uint64_t v = 0;
            std::memcpy(&v, data, 8);
            return ArrowArrayAppendUInt(&array, static_cast<std::int64_t>(v)) == NANOARROW_OK;
        }
        case FixedFmt::kF32: {
            float v = 0;
            std::memcpy(&v, data, 4);
            return ArrowArrayAppendDouble(&array, static_cast<double>(v)) == NANOARROW_OK;
        }
        case FixedFmt::kF64: {
            double v = 0;
            std::memcpy(&v, data, 8);
            return ArrowArrayAppendDouble(&array, v) == NANOARROW_OK;
        }
        case FixedFmt::kFixedBinary: {
            ArrowBufferView view{};
            view.data.data = data;
            view.size_bytes = static_cast<int64_t>(width);
            return ArrowArrayAppendBytes(&array, view) == NANOARROW_OK;
        }
        default:
            error = "unsupported fixed arrow format in fast path";
            return false;
    }
}

// One column's decode plan, resolved once before the row loop (no per-row metadata/string work).
struct ColumnPlan {
    enum class Kind { Skip, Blob, Variable, Fixed, FixedSizeList, Dictionary } kind = Kind::Skip;
    ArrowArray* array = nullptr;
    const LanceField* field = nullptr;      // Blob path needs the full field
    ColumnValues* values = nullptr;
    const std::vector<std::string>* dict = nullptr;
    BlobHandling blob_shape = BlobHandling::Ingest;  // Blob: the shape the batch schema asks for
    std::size_t width = 0;                   // Fixed
    std::size_t inner_width = 0;             // FixedSizeList of FixedSizeList (W1a): the inner list's size
    FixedFmt fmt = FixedFmt::kUnsupported;   // Fixed
    /// The struct and list arrays from the top-level field down to the leaf `array`, outermost
    /// first. When the decoded column carries `layers` (a list above it, or a struct that can be
    /// null), those fill these nodes one to one.
    struct Node {
        /// FixedSizeList (W1k4): a fixed_size_list of structs, `items` elements a row. Its elements are the
        /// struct's leaf columns; its layer has no repetition and counts elements, so a row is `items` of them.
        enum class Kind { Struct, List, LargeList, FixedSizeList } kind;
        ArrowArray* array;
        std::uint64_t items = 0;
    };
    std::vector<Node> nodes;
    bool under_list() const {
        return std::any_of(nodes.begin(), nodes.end(), [](const Node& n) { return n.kind != Node::Kind::Struct; });
    }
};

// Bulk-fill a fixed-width child array's data buffer from the already-decoded column bytes.
/// Attach a decoded validity bitmap to `child`. Arrow buffer 0 is the validity bitmap in exactly the
/// layout the decoder produces (LSB-first, bit set == valid), so this is a straight copy.
/// Deallocator for a buffer whose memory is owned by a heap `std::vector<uint8_t>`.
/// nanoarrow hands `allocator->private_data` straight back to us; it is the vector itself.
void release_adopted_vector(struct ArrowBufferAllocator* allocator, std::uint8_t* /*ptr*/,
                            std::int64_t /*size*/) {
    auto* owned = static_cast<std::vector<std::uint8_t>*>(allocator->private_data);
    buffer_pool::give(std::move(*owned));  // large ones are kept for the next read (buffer_pool.hpp)
    delete owned;
}

/// Hand a decoded vector's memory to `out` WITHOUT copying it.
///
/// This is the whole of plan item 4.1. The decoder produces each column into a std::vector, and every
/// fill_* helper below used to ArrowBufferAppend it into the Arrow buffer -- so the decoded column and
/// its Arrow copy were both live, and a single-fragment read peaked at 2.01x the dataset (measured; see
/// notes/PROGRESS.md). Adopting the vector's storage instead makes that a move.
///
/// nanoarrow documents ArrowBufferDeallocator for exactly this ("avoid copying an existing buffer that
/// was not allocated using the infrastructure provided here"). The vector moves to the heap and the
/// ArrowBuffer owns it from here on.
///
/// An EMPTY vector is deliberately not adopted: ArrowBufferReset only calls the deallocator when
/// `data != NULL`, so a zero-length vector would leak the heap object it was moved into. An empty
/// Arrow buffer is already the correct representation, so there is nothing to do.
bool adopt_into_buffer(std::vector<std::uint8_t>&& bytes, ArrowBuffer* out, std::string& error) {
    if (bytes.empty()) {
        return true;
    }
    auto* owned = new std::vector<std::uint8_t>(std::move(bytes));
    if (ArrowBufferSetAllocator(out, ArrowBufferDeallocator(&release_adopted_vector, owned)) !=
        NANOARROW_OK) {
        // Only possible if the buffer already holds data, which would mean this column was filled
        // twice. Refuse rather than leak or double-own.
        delete owned;
        error = "cannot adopt a decoded buffer into an Arrow buffer that already holds data";
        return false;
    }
    out->data = owned->data();
    out->size_bytes = static_cast<std::int64_t>(owned->size());
    out->capacity_bytes = static_cast<std::int64_t>(owned->capacity());
    return true;
}

bool fill_validity(ArrowArray* child, ColumnValues& values, std::int64_t rows, std::string& error) {
    if (values.validity.empty()) {
        child->null_count = 0;
        return true;
    }
    const auto expected = static_cast<std::size_t>((rows + 7) / 8);
    if (values.validity.size() < expected) {
        error = "validity bitmap covers fewer rows than the column has";
        return false;
    }
    // The decoder sizes the bitmap to whole bytes over the rows it appended, which can exceed
    // `expected` only by trailing padding bits Arrow ignores. Trim before adopting so the buffer's
    // length is exactly what Arrow expects.
    values.validity.resize(expected);
    if (!adopt_into_buffer(std::move(values.validity), ArrowArrayBuffer(child, 0), error)) {
        return false;
    }
    child->null_count = static_cast<std::int64_t>(values.null_count);
    return true;
}

/// What a nested node was filled with, kept so every other leaf under it can be checked against it.
struct FilledNode {
    std::vector<std::int64_t> offsets;
    std::vector<std::uint8_t> validity;
    std::uint64_t length = 0;
};

bool same_validity(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b, std::uint64_t length) {
    for (std::uint64_t i = 0; i < length; ++i) {
        const bool va = a.empty() || ((a[static_cast<std::size_t>(i >> 3U)] >> (i & 7U)) & 1U) != 0U;
        const bool vb = b.empty() || ((b[static_cast<std::size_t>(i >> 3U)] >> (i & 7U)) & 1U) != 0U;
        if (va != vb) {
            return false;
        }
    }
    return true;
}

/// Give each struct and list array above a leaf its validity (and a list its offsets) from the
/// decoded column's layers. A node shared by several leaves -- a list of structs has one leaf per
/// field -- is filled by the first and must be described identically by every other: they were
/// written together, so a disagreement means a corrupt file, never a choice.
bool fill_nested_nodes(ColumnPlan& plan, std::int64_t rows, std::map<ArrowArray*, FilledNode>& filled,
                       std::string& error) {
    auto& layers = plan.values->layers;
    const auto& name = plan.field->name;
    // A sparse page carries an all-valid validity layer for each Arrow level that has a validity, and for a leaf
    // that is not nullable as well (a map's keys: the entries struct's layer and the key's own), which the plan does
    // not count. An all-valid struct layer says nothing about any row, so the innermost ones go while the layers
    // outnumber the plan's levels; the count is checked below as before.
    while (layers.size() > plan.nodes.size() && !layers.back().is_list && layers.back().null_count == 0U) {
        layers.pop_back();
    }
    // A fixed_size_list node's layer counts its elements (every row's `items`): it becomes one entry a row, valid
    // when the row's first element says so (Lance marks a null row's elements all null at that layer). The struct
    // layers directly above it count the same elements (a struct's validity is one entry per element here, as in
    // struct<fixed_size_list<struct>>), so each shrinks by the same factor, up to the nearest list: a list's offsets
    // already index the fixed-size list's rows.
    if (layers.size() == plan.nodes.size()) {
        for (std::size_t k = layers.size(); k-- > 0;) {
            const auto& node = plan.nodes[k];
            if (node.kind != ColumnPlan::Node::Kind::FixedSizeList) {
                continue;
            }
            for (std::size_t up = k + 1; up-- > 0;) {
                auto& layer = layers[up];
                if (up == k && layer.fsl_rows) {
                    // Converted by the decoder already (a column cut by its layers; see convert_fixed_size_list).
                    continue;
                }
                if (layer.is_list) {
                    if (up == k) {
                        error = "nested column '" + name + "': a fixed_size_list layer of " +
                                std::to_string(layer.length) + " elements is not whole rows of " +
                                std::to_string(node.items);
                        return false;
                    }
                    break;
                }
                if (node.items == 0U || layer.length % node.items != 0U) {
                    error = "nested column '" + name + "': a fixed_size_list layer of " + std::to_string(layer.length) +
                            " elements is not whole rows of " + std::to_string(node.items);
                    return false;
                }
                const auto row_count = layer.length / node.items;
                if (!layer.validity.empty()) {
                    std::vector<std::uint8_t> bits(static_cast<std::size_t>((row_count + 7U) / 8U), 0U);
                    std::uint64_t nulls = 0;
                    for (std::uint64_t r = 0; r < row_count; ++r) {
                        const auto e = r * node.items;
                        if (((layer.validity[static_cast<std::size_t>(e >> 3U)] >> (e & 7U)) & 1U) != 0U) {
                            bits[static_cast<std::size_t>(r >> 3U)] |= static_cast<std::uint8_t>(1U << (r & 7U));
                        } else {
                            ++nulls;
                        }
                    }
                    layer.validity = std::move(bits);
                    layer.null_count = nulls;
                }
                layer.length = row_count;
            }
        }
    }
    if (layers.size() != plan.nodes.size() || layers.empty() ||
        layers.front().length != static_cast<std::uint64_t>(rows)) {
        error = "nested column '" + name + "' decoded to a different shape than its schema (" +
                std::to_string(layers.size()) + " layers for " + std::to_string(plan.nodes.size()) + " levels)";
        return false;
    }
    for (std::size_t k = 0; k < layers.size(); ++k) {
        auto& layer = layers[k];
        const auto& node = plan.nodes[k];
        const bool is_fsl = node.kind == ColumnPlan::Node::Kind::FixedSizeList;
        const bool is_list = node.kind != ColumnPlan::Node::Kind::Struct && !is_fsl;
        if (layer.is_list != is_list || (is_list && layer.offsets.size() != layer.length + 1U)) {
            error = "nested column '" + name + "': layer " + std::to_string(k) + " does not match its schema";
            return false;
        }
        if (const auto seen = filled.find(node.array); seen != filled.end()) {
            if (seen->second.length != layer.length || seen->second.offsets != layer.offsets ||
                !same_validity(seen->second.validity, layer.validity, layer.length)) {
                error = "nested column '" + name + "' disagrees with its sibling fields about a shared list or "
                        "struct; the file is inconsistent";
                return false;
            }
            continue;
        }
        filled[node.array] = FilledNode{layer.offsets, layer.validity, layer.length};
        ArrowArray* array = node.array;
        array->null_count = 0;
        if (!layer.validity.empty()) {
            layer.validity.resize(static_cast<std::size_t>((layer.length + 7U) / 8U));
            if (!adopt_into_buffer(std::move(layer.validity), ArrowArrayBuffer(array, 0), error)) {
                return false;
            }
            array->null_count = static_cast<std::int64_t>(layer.null_count);
        }
        if (is_list) {
            const bool large = node.kind == ColumnPlan::Node::Kind::LargeList;
            std::vector<std::uint8_t> offsets(layer.offsets.size() * (large ? 8U : 4U));
            for (std::size_t i = 0; i < layer.offsets.size(); ++i) {
                const auto value = layer.offsets[i];
                if (large) {
                    std::memcpy(offsets.data() + i * 8U, &value, 8U);
                } else {
                    if (value > std::numeric_limits<std::int32_t>::max()) {
                        error = "list column '" + name + "' has more than 2^31 elements in one batch; "
                                "read it as large_list";
                        return false;
                    }
                    const auto narrow = static_cast<std::int32_t>(value);
                    std::memcpy(offsets.data() + i * 4U, &narrow, 4U);
                }
            }
            if (!adopt_into_buffer(std::move(offsets), ArrowArrayBuffer(array, 1), error)) {
                return false;
            }
        }
        array->length = static_cast<std::int64_t>(layer.length);
    }
    return true;
}

bool fill_fixed_child(ArrowArray* child, std::vector<std::uint8_t>&& bytes, std::int64_t rows,
                      FixedFmt fmt, std::string& error) {
    ArrowBuffer* data = ArrowArrayBuffer(child, 1);
    // bool is the one fixed type that cannot be adopted: it is a byte per value on disk and a BIT per
    // value in the Arrow buffer, so the bits have to be packed somewhere. They are packed into a fresh
    // vector, which is then adopted -- so this path still copies once (unavoidably) rather than twice.
    if (fmt == FixedFmt::kBool) {
        std::vector<std::uint8_t> packed;
        boolpack::pack_lsb_first(bytes.data(), static_cast<std::size_t>(rows), packed);
        if (!adopt_into_buffer(std::move(packed), data, error)) {
            return false;
        }
        child->length = rows;
        return true;
    }
    if (!adopt_into_buffer(std::move(bytes), data, error)) {
        return false;
    }
    child->length = rows;
    return true;
}

// Bulk-fill a variable-width child array's offsets+data buffers from the decoded column.
bool fill_variable_child(ArrowArray* child, VariableWidthColumnValues& v, std::int64_t rows,
                         std::string& error) {
    if (!adopt_into_buffer(std::move(v.offsets), ArrowArrayBuffer(child, 1), error) ||
        !adopt_into_buffer(std::move(v.data), ArrowArrayBuffer(child, 2), error)) {
        return false;
    }
    child->length = rows;
    return true;
}

/// A blob leaf of `length` values (items, under a list), appended one by one into its child array --
/// descriptions, locations or bytes, as the column's shape asks.
bool fill_blob_column(ColumnPlan& plan, std::int64_t length, std::string& error) {
    if (ArrowArrayStartAppending(plan.array) != NANOARROW_OK) {
        error = "failed to start the blob column " + plan.field->name;
        return false;
    }
    for (std::int64_t row = 0; row < length; ++row) {
        if (!append_column_value_at_row(*plan.field, *plan.values, row, plan.dict, *plan.array, error,
                                        plan.blob_shape)) {
            return false;
        }
    }
    return true;
}

/// An Arrow dictionary column from its decoded values: indices into the dictionary it was stored
/// with (unused entries and their order kept), or -- when a value is not in it, which only a
/// dictionary lost on the way could cause -- into the values in order of first appearance.
bool fill_dictionary_column(ColumnPlan& plan, std::int64_t rows, std::string& error) {
    ColumnValues& values = *plan.values;
    const bool variable = values.kind == ColumnValues::Kind::VariableWidth;
    const bool large = values.variable.large;
    const auto value_at = [&](std::int64_t r) -> std::string_view {
        if (!variable) {
            return {reinterpret_cast<const char*>(values.fixed.data() + static_cast<std::size_t>(r) * plan.width),
                    plan.width};
        }
        std::uint64_t s = 0;
        std::uint64_t e = 0;
        if (large) {
            std::memcpy(&s, values.variable.offsets.data() + static_cast<std::size_t>(r) * 8U, 8U);
            std::memcpy(&e, values.variable.offsets.data() + static_cast<std::size_t>(r + 1) * 8U, 8U);
        } else {
            std::uint32_t s32 = 0;
            std::uint32_t e32 = 0;
            std::memcpy(&s32, values.variable.offsets.data() + static_cast<std::size_t>(r) * 4U, 4U);
            std::memcpy(&e32, values.variable.offsets.data() + static_cast<std::size_t>(r + 1) * 4U, 4U);
            s = s32;
            e = e32;
        }
        return {reinterpret_cast<const char*>(values.variable.data.data() + s), static_cast<std::size_t>(e - s)};
    };
    const auto valid = [&](std::int64_t r) {
        return values.validity.empty() ||
               ((values.validity[static_cast<std::size_t>(r) >> 3U] >> (static_cast<std::size_t>(r) & 7U)) & 1U) != 0U;
    };
    if (variable ? values.variable.offsets.size() < static_cast<std::size_t>(rows + 1) * (large ? 8U : 4U)
                 : values.fixed.size() < static_cast<std::size_t>(rows) * plan.width) {
        error = "dictionary column '" + plan.field->name + "' decoded fewer values than it has rows";
        return false;
    }
    std::vector<std::string> entries;
    std::unordered_map<std::string_view, std::uint64_t> lookup;
    std::vector<std::uint64_t> index(static_cast<std::size_t>(rows), 0U);
    bool stored = values.dictionary != nullptr;
    if (stored) {
        entries = *values.dictionary;
        for (std::size_t i = 0; i < entries.size(); ++i) {
            lookup.emplace(std::string_view(entries[i]), i);
        }
        for (std::int64_t r = 0; r < rows && stored; ++r) {
            if (!valid(r)) {
                continue;
            }
            const auto it = lookup.find(value_at(r));
            stored = it != lookup.end();
            if (stored) {
                index[static_cast<std::size_t>(r)] = it->second;
            }
        }
    }
    if (!stored) {
        entries.clear();
        lookup.clear();
        entries.reserve(64);
        std::vector<std::string_view> order;
        for (std::int64_t r = 0; r < rows; ++r) {
            if (!valid(r)) {
                continue;
            }
            const auto v = value_at(r);
            const auto [it, inserted] = lookup.emplace(v, order.size());
            if (inserted) {
                order.push_back(v);
            }
            index[static_cast<std::size_t>(r)] = it->second;
        }
        for (const auto& v : order) {
            entries.emplace_back(v);
        }
    }
    // The indices, at the index type's width.
    const std::string& format = plan.field->dictionary_index_format;
    const std::size_t width = format == "c" || format == "C" ? 1U : format == "s" || format == "S" ? 2U
                              : format == "i" || format == "I"                                  ? 4U
                                                                                                : 8U;
    const bool is_signed = format == "c" || format == "s" || format == "i" || format == "l";
    const std::uint64_t limit = width == 8U ? (is_signed ? std::uint64_t{INT64_MAX} : UINT64_MAX)
                                            : (std::uint64_t{1} << (width * 8U - (is_signed ? 1U : 0U))) - 1U;
    if (!entries.empty() && entries.size() - 1U > limit) {
        error = "dictionary column '" + plan.field->name + "' has more entries than its index type can address";
        return false;
    }
    std::vector<std::uint8_t> indices(static_cast<std::size_t>(rows) * width);
    for (std::size_t r = 0; r < index.size(); ++r) {
        std::memcpy(indices.data() + r * width, &index[r], width);  // little-endian
    }
    if (!fill_validity(plan.array, values, rows, error) ||
        !adopt_into_buffer(std::move(indices), ArrowArrayBuffer(plan.array, 1), error)) {
        return false;
    }
    plan.array->length = rows;
    ArrowArray* dict = plan.array->dictionary;
    if (dict == nullptr) {
        error = "dictionary column '" + plan.field->name + "' has no dictionary array";
        return false;
    }
    const auto n = static_cast<std::int64_t>(entries.size());
    dict->null_count = 0;
    if (variable) {
        std::vector<std::uint8_t> offsets(static_cast<std::size_t>(n + 1) * (large ? 8U : 4U));
        std::vector<std::uint8_t> data;
        std::uint64_t at = 0;
        for (std::int64_t i = 0; i <= n; ++i) {
            if (large) {
                std::memcpy(offsets.data() + static_cast<std::size_t>(i) * 8U, &at, 8U);
            } else {
                const auto at32 = static_cast<std::uint32_t>(at);
                std::memcpy(offsets.data() + static_cast<std::size_t>(i) * 4U, &at32, 4U);
            }
            if (i < n) {
                const auto& e = entries[static_cast<std::size_t>(i)];
                data.insert(data.end(), e.begin(), e.end());
                at += e.size();
            }
        }
        VariableWidthColumnValues v;
        v.offsets = std::move(offsets);
        v.data = std::move(data);
        return fill_variable_child(dict, v, n, error);
    }
    std::vector<std::uint8_t> bytes;
    bytes.reserve(entries.size() * plan.width);
    for (const auto& e : entries) {
        bytes.insert(bytes.end(), e.begin(), e.end());
    }
    return fill_fixed_child(dict, std::move(bytes), n, plan.fmt, error);
}

/// The URI dictionary of each dictionary-encoded blob column (nanolance extension), by field id.
std::unordered_map<std::int32_t, std::vector<std::string>> blob_uri_dictionaries(const LanceSchemaMapping& mapping) {
    std::unordered_map<std::int32_t, std::vector<std::string>> out;
    for (const auto& f : mapping.fields) {
        if (f.extension_name == "lance.blob.v2") {
            const auto it = f.metadata.find(kBlobV2UriDictMetadataKey);
            if (it != f.metadata.end()) {
                out.emplace(f.id, blob_v2_parse_uri_dictionary(it->second));
            }
        }
    }
    return out;
}

/// What a schema node is, as far as choosing its plan goes.
struct NodeShape {
    bool is_blob = false;
    bool is_fsl = false;
    bool is_struct = false;
    std::string fsl_element;
    std::uint64_t fsl_items = 0;
};

NodeShape node_shape(const LanceField& field, const ArrowSchema& node_schema) {
    NodeShape shape;
    shape.is_blob = field.extension_name == "lance.blob.v2" || lance_field_is_legacy_blob(field);
    shape.is_fsl = lance_fixed_size_list_parts(field.logical_type, shape.fsl_element, shape.fsl_items);
    shape.is_struct = !shape.is_blob && !shape.is_fsl && node_schema.format != nullptr && node_schema.format[0] == '+';
    return shape;
}

bool any_list_node(const std::vector<ColumnPlan::Node>& path) {
    return std::any_of(path.begin(), path.end(),
                       [](const ColumnPlan::Node& n) { return n.kind != ColumnPlan::Node::Kind::Struct; });
}

/// Resolves every column's decode plan ONCE (field lookup, kind, width, format, dict) so the row loop
/// does zero per-row metadata/string work -- this was ~27% of read instructions (callgrind).
///
/// `plans` is flat over LEAF columns wherever they sit in the schema. A plain struct column (anything but
/// the lance.blob.v2 extension, which has its own packed representation) is not a leaf: its data lives in
/// its children's columns, exactly as the writer laid it out, so it contributes its descendants here and
/// is recorded in `struct_nodes` for its length to be set once the leaves are filled. (Refusing them made
/// nanolance unable to read back a struct column it had just written correctly.)
struct PlanCollector {
    const LanceSchemaMapping& mapping;
    std::unordered_map<std::int32_t, ColumnValues>& decoded;
    const std::unordered_map<std::int32_t, std::vector<std::string>>& blob_uri_dicts;
    std::vector<ColumnPlan> plans;
    std::vector<ArrowArray*> struct_nodes;
    std::string error;

    bool collect(const ArrowSchema* node_schema, ArrowArray* node_array, std::int32_t parent_id,
                 std::vector<ColumnPlan::Node> path, std::size_t occurrence);
    bool collect_list(const LanceField& field, const ArrowSchema& node_schema, ArrowArray& node_array,
                      std::vector<ColumnPlan::Node> path);
    bool collect_struct(const LanceField& field, const ArrowSchema& node_schema, ArrowArray& node_array,
                        std::vector<ColumnPlan::Node> path);
    bool collect_leaf(const LanceField& field, const ArrowSchema& node_schema, ArrowArray& node_array,
                      std::vector<ColumnPlan::Node> path, const NodeShape& shape);
    bool collect_fsl_of_struct(const LanceField& field, const ArrowSchema& node_schema, ArrowArray& node_array,
                               std::vector<ColumnPlan::Node> path, const NodeShape& shape);
    bool classify_leaf(ColumnPlan& plan, const LanceField& field, const ArrowSchema& node_schema,
                       const NodeShape& shape);
    bool plan_fixed_size_list(ColumnPlan& plan, const LanceField& field, const ArrowSchema& node_schema,
                              const NodeShape& shape);
};

bool PlanCollector::collect(const ArrowSchema* node_schema, ArrowArray* node_array, std::int32_t parent_id,
                            std::vector<ColumnPlan::Node> path, std::size_t occurrence) {
    if (node_schema == nullptr || node_schema->name == nullptr || node_array == nullptr) {
        error = "batch schema child is missing";
        return false;
    }
    const auto* field = find_mapping_field_by_name_under(mapping, node_schema->name, parent_id, occurrence);
    if (field == nullptr) {
        error = "mapping field not found for schema child ";
        error += node_schema->name;
        return false;
    }
    if (lance_logical_type_is_list(field->logical_type)) {
        return collect_list(*field, *node_schema, *node_array, std::move(path));
    }
    const auto shape = node_shape(*field, *node_schema);
    if (shape.is_struct) {
        return collect_struct(*field, *node_schema, *node_array, std::move(path));
    }
    return collect_leaf(*field, *node_schema, *node_array, std::move(path), shape);
}

/// A list array is not a leaf: its data lives in the element's column, which carries every list layer
/// above it.
bool PlanCollector::collect_list(const LanceField& field, const ArrowSchema& node_schema, ArrowArray& node_array,
                                 std::vector<ColumnPlan::Node> path) {
    if (node_schema.n_children != 1 || node_array.n_children != 1 || node_schema.children[0] == nullptr) {
        error = "list array has no element child for " + field.name;
        return false;
    }
    path.push_back({lance_logical_type_is_large_list(field.logical_type) ? ColumnPlan::Node::Kind::LargeList
                                                                         : ColumnPlan::Node::Kind::List,
                    &node_array});
    return collect(node_schema.children[0], node_array.children[0], field.id, std::move(path), 0U);
}

/// A struct contributes its children. Outside a list it has one entry per row and is sized once its
/// leaves are filled; a struct in a list is sized by its layer. An empty struct is valid in every row.
bool PlanCollector::collect_struct(const LanceField& field, const ArrowSchema& node_schema, ArrowArray& node_array,
                                   std::vector<ColumnPlan::Node> path) {
    const bool under_list = any_list_node(path);
    if (node_schema.n_children == 0) {
        if (under_list) {
            error = "column '" + field.name + "': an empty struct in a list is not read yet";
            return false;
        }
        struct_nodes.push_back(&node_array);
        return true;
    }
    if (!under_list) {
        struct_nodes.push_back(&node_array);
    }
    path.push_back({ColumnPlan::Node::Kind::Struct, &node_array});
    for (std::int64_t i = 0; i < node_schema.n_children; ++i) {
        if (node_array.children == nullptr || i >= node_array.n_children) {
            error = "struct array is missing children for ";
            error += field.name;
            return false;
        }
        if (!collect(node_schema.children[i], node_array.children[i], field.id, path,
                     same_name_occurrence(&node_schema, i))) {
            return false;
        }
    }
    return true;
}

bool PlanCollector::collect_leaf(const LanceField& field, const ArrowSchema& node_schema, ArrowArray& node_array,
                                 std::vector<ColumnPlan::Node> path, const NodeShape& shape) {
    ColumnPlan plan;
    plan.array = &node_array;
    plan.field = &field;
    plan.nodes = std::move(path);
    // A fixed_size_list of structs has no column of its own, and is read under a list as
    // collect_fsl_of_struct reads it (a list's offsets count its rows, and the layer of its elements is the
    // struct's).
    const bool fsl_of_struct_under_list = shape.is_fsl && shape.fsl_element == "struct";
    if (plan.under_list() && !shape.is_blob && field.column_index < 0 && !fsl_of_struct_under_list) {
        error = "column '" + field.name + "': a list of " + field.logical_type + " is not read yet";
        return false;
    }
    if (shape.is_fsl && field.column_index < 0) {
        return collect_fsl_of_struct(field, node_schema, node_array, std::move(plan.nodes), shape);
    }
    if (!shape.is_blob && field.column_index < 0) {
        plan.kind = ColumnPlan::Kind::Skip;
        plans.push_back(std::move(plan));
        return true;
    }
    const auto col_it = decoded.find(field.id);
    if (col_it == decoded.end()) {
        error = "missing decoded column for ";
        error += field.name;
        return false;
    }
    plan.values = &col_it->second;
    if (!classify_leaf(plan, field, node_schema, shape)) {
        return false;
    }
    plans.push_back(std::move(plan));
    return true;
}

/// fixed_size_list<struct> (W1k4): the elements live in the struct's leaf columns, under a layer with no
/// repetition that counts elements; the list node is sized and made valid from it. The lists above this
/// node stay on the path.
bool PlanCollector::collect_fsl_of_struct(const LanceField& field, const ArrowSchema& node_schema,
                                          ArrowArray& node_array, std::vector<ColumnPlan::Node> path,
                                          const NodeShape& shape) {
    if (shape.fsl_element != "struct" || node_schema.n_children != 1 || node_array.n_children != 1 ||
        node_schema.children[0] == nullptr || node_array.children[0] == nullptr) {
        error = "column '" + field.name + "': a " + field.logical_type + " is not read yet";
        return false;
    }
    path.push_back({ColumnPlan::Node::Kind::FixedSizeList, &node_array, shape.fsl_items});
    return collect(node_schema.children[0], node_array.children[0], field.id, std::move(path), 0U);
}

bool PlanCollector::classify_leaf(ColumnPlan& plan, const LanceField& field, const ArrowSchema& node_schema,
                                  const NodeShape& shape) {
    if (shape.is_blob) {
        plan.kind = ColumnPlan::Kind::Blob;
        const auto dict = blob_uri_dicts.find(field.id);
        plan.dict = dict == blob_uri_dicts.end() ? nullptr : &dict->second;
        const std::string format = node_schema.format != nullptr ? node_schema.format : "";
        plan.blob_shape = format == "Z"                  ? BlobHandling::Binary
                          : node_schema.n_children == 6  ? BlobHandling::Locations
                          : node_schema.n_children == 5  ? BlobHandling::Descriptions
                          : node_schema.n_children == 2 && lance_field_is_legacy_blob(field)
                              ? BlobHandling::Descriptions
                                                         : BlobHandling::Ingest;
    } else if (!field.dictionary_index_format.empty()) {
        plan.kind = ColumnPlan::Kind::Dictionary;  // the values, given back as indices
        plan.width = lance_logical_type_value_bytes(field.logical_type);
        plan.fmt = fixed_fmt_code(field.arrow_format);
    } else if (shape.is_fsl) {
        return plan_fixed_size_list(plan, field, node_schema, shape);
    } else if (lance_field_is_variable_width(field.logical_type)) {
        plan.kind = ColumnPlan::Kind::Variable;
    } else {
        plan.kind = ColumnPlan::Kind::Fixed;
        plan.width = lance_logical_type_value_bytes(field.logical_type);
        plan.fmt = fixed_fmt_code(field.arrow_format);
    }
    return true;
}

/// One physical column of N-element rows. The decoded bytes ARE the child's values buffer: N elements per
/// row, back to back.
bool PlanCollector::plan_fixed_size_list(ColumnPlan& plan, const LanceField& field, const ArrowSchema& node_schema,
                                         const NodeShape& shape) {
    plan.kind = ColumnPlan::Kind::FixedSizeList;
    plan.width = static_cast<std::size_t>(shape.fsl_items);
    plan.fmt = fixed_fmt_code(node_schema.children != nullptr && node_schema.n_children == 1
                                  ? node_schema.children[0]->format
                                  : "");
    if (shape.fsl_element.rfind("fixed_size_list:", 0) != 0) {
        return true;
    }
    // fixed_size_list<fixed_size_list<T, a>, b> (W1a): the values are the inner list's child.
    std::string inner_element;
    std::uint64_t inner_items = 0;
    if (!lance_fixed_size_list_parts(shape.fsl_element, inner_element, inner_items) ||
        node_schema.n_children != 1 || node_schema.children[0]->n_children != 1 ||
        node_schema.children[0]->children[0] == nullptr) {
        error = "column '" + field.name + "': a " + field.logical_type + " is not read yet";
        return false;
    }
    plan.inner_width = static_cast<std::size_t>(inner_items);
    plan.fmt = fixed_fmt_code(node_schema.children[0]->children[0]->format);
    return true;
}

/// Whether every column can be built in one bulk copy from its decoded values (no skipped logical field).
bool bulk_fillable(const std::vector<ColumnPlan>& plans) {
    return std::all_of(plans.begin(), plans.end(), [](const ColumnPlan& plan) {
        return plan.kind == ColumnPlan::Kind::Fixed || plan.kind == ColumnPlan::Kind::Variable ||
               plan.kind == ColumnPlan::Kind::FixedSizeList || plan.kind == ColumnPlan::Kind::Dictionary ||
               plan.kind == ColumnPlan::Kind::Blob;
    });
}

/// A leaf under fixed_size_lists and structs alone, none of them ever null (W1k4): the decoder gives it no
/// layers, so each node gets an all-valid one counting the leaf's elements -- the batch's rows times each
/// fixed_size_list's size (fill_nested_nodes sizes the lists).
void add_fixed_size_list_layers(ColumnPlan& plan, std::int64_t length) {
    const bool fsl_only =
        !plan.nodes.empty() &&
        std::all_of(plan.nodes.begin(), plan.nodes.end(),
                    [](const ColumnPlan::Node& n) {
                        return n.kind == ColumnPlan::Node::Kind::Struct ||
                               n.kind == ColumnPlan::Node::Kind::FixedSizeList;
                    }) &&
        std::any_of(plan.nodes.begin(), plan.nodes.end(),
                    [](const ColumnPlan::Node& n) { return n.kind == ColumnPlan::Node::Kind::FixedSizeList; });
    if (!fsl_only || !plan.values->layers.empty()) {
        return;
    }
    std::uint64_t elements = static_cast<std::uint64_t>(length);
    for (const auto& node : plan.nodes) {
        if (node.kind == ColumnPlan::Node::Kind::FixedSizeList) {
            elements *= node.items;
        }
    }
    plan.values->layers.resize(plan.nodes.size());
    for (auto& layer : plan.values->layers) {
        layer.is_list = false;
        layer.length = elements;
    }
}

/// Adopts `bits` (if any) as the validity of `array`'s `count` elements; `what` names them in an error.
bool adopt_element_validity(std::vector<std::uint8_t>& bits, std::uint64_t count, std::uint64_t null_count,
                            ArrowArray* array, const char* what, std::string& error) {
    array->null_count = 0;
    if (bits.empty()) {
        return true;
    }
    const auto expected = static_cast<std::size_t>((count + 7U) / 8U);
    if (bits.size() < expected) {
        error = std::string(what) + " validity covers fewer elements than the column has";
        return false;
    }
    bits.resize(expected);
    const bool ok = adopt_into_buffer(std::move(bits), ArrowArrayBuffer(array, 0), error);
    array->null_count = static_cast<std::int64_t>(null_count);
    return ok;
}

/// fixed_size_list<fixed_size_list<T, a>, b> (W1a): the outer child is the inner list array, whose child
/// holds the a*b values a row. Each level's validity is its own bitmap.
bool fill_nested_fixed_size_list(ColumnPlan& plan, std::int64_t leaf_length, std::string& error) {
    ArrowArray* outer = plan.array->n_children == 1 ? plan.array->children[0] : nullptr;
    ArrowArray* leaf = outer != nullptr && outer->n_children == 1 ? outer->children[0] : nullptr;
    std::uint64_t outer_length = 0;
    std::uint64_t leaf_count = 0;
    if (leaf == nullptr ||
        !checked_mul(static_cast<std::uint64_t>(leaf_length), static_cast<std::uint64_t>(plan.width), outer_length) ||
        !checked_mul(outer_length, static_cast<std::uint64_t>(plan.inner_width), leaf_count) ||
        leaf_count > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        error = "nested fixed_size_list column has no child arrays or too many elements";
        return false;
    }
    auto& values = *plan.values;
    const bool ok = adopt_element_validity(values.outer_item_validity, outer_length, values.outer_item_null_count,
                                           outer, "nested fixed_size_list outer", error) &&
                    adopt_element_validity(values.item_validity, leaf_count, values.item_null_count, leaf,
                                           "nested fixed_size_list element", error) &&
                    fill_fixed_child(leaf, std::move(values.fixed), static_cast<std::int64_t>(leaf_count), plan.fmt,
                                     error);
    outer->length = static_cast<std::int64_t>(outer_length);
    plan.array->length = leaf_length;
    return ok;
}

/// Row-level validity sits on the list; the child carries every row's N elements, including a null row's,
/// which is what Arrow's fixed_size_list layout requires.
bool fill_fixed_size_list(ColumnPlan& plan, std::int64_t leaf_length, std::string& error) {
    ArrowArray* child = plan.array->n_children == 1 ? plan.array->children[0] : nullptr;
    std::uint64_t child_length = 0;
    if (child == nullptr ||
        !checked_mul(static_cast<std::uint64_t>(leaf_length), static_cast<std::uint64_t>(plan.width), child_length) ||
        child_length > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        error = "fixed_size_list column has no child array or too many elements";
        return false;
    }
    auto& values = *plan.values;
    const bool ok = adopt_element_validity(values.item_validity, child_length, values.item_null_count, child,
                                           "fixed_size_list element", error) &&
                    fill_fixed_child(child, std::move(values.fixed), static_cast<std::int64_t>(child_length),
                                     plan.fmt, error);
    plan.array->length = leaf_length;
    return ok;
}

/// One leaf column of the bulk path: its list and struct nodes, its validity, then its values.
bool fill_bulk_leaf(ColumnPlan& plan, std::int64_t length, std::map<ArrowArray*, FilledNode>& filled,
                    std::string& error) {
    // A nested column's leaf holds ITEMS: as many as its innermost layer has children.
    std::int64_t leaf_length = length;
    add_fixed_size_list_layers(plan, length);
    if (!plan.values->layers.empty()) {
        const auto& inner = plan.values->layers.back();
        leaf_length = static_cast<std::int64_t>(inner.is_list ? static_cast<std::uint64_t>(inner.offsets.back())
                                                              : inner.length);
        if (!fill_nested_nodes(plan, length, filled, error)) {
            return false;
        }
    } else if (plan.under_list()) {
        error = "column '" + plan.field->name + "' sits under a list but decoded with no list layers";
        return false;
    }
    if (plan.kind == ColumnPlan::Kind::Blob) {
        // A blob leaf is built value by value (each is read or described where it is stored), into its own
        // child alone; its nulls and length come from the appends.
        return fill_blob_column(plan, leaf_length, error);
    }
    // Validity first: nanoarrow expects buffer 0 filled before the data buffers it sizes against, and
    // both fill_* helpers set child->length/null_count at the end.
    if (!fill_validity(plan.array, *plan.values, leaf_length, error)) {
        return false;
    }
    bool ok = false;
    if (plan.kind == ColumnPlan::Kind::FixedSizeList) {
        ok = plan.inner_width != 0U ? fill_nested_fixed_size_list(plan, leaf_length, error)
                                    : fill_fixed_size_list(plan, leaf_length, error);
    } else if (plan.kind == ColumnPlan::Kind::Dictionary) {
        ok = fill_dictionary_column(plan, leaf_length, error);
    } else {
        ok = plan.kind == ColumnPlan::Kind::Fixed
                 ? fill_fixed_child(plan.array, std::move(plan.values->fixed), leaf_length, plan.fmt, error)
                 : fill_variable_child(plan.array, plan.values->variable, leaf_length, error);
    }
    if (ok) {
        plan.array->null_count = static_cast<std::int64_t>(plan.values->null_count);
    }
    return ok;
}

/// The bulk path: each child's Arrow buffers built in one copy from the decoded column, no per-row
/// append/FinishElement. (ArrowArrayStartAppending is for the row path only: it pre-seeds the leading 0
/// offset on variable arrays.)
bool fill_bulk(std::vector<ColumnPlan>& plans, const std::vector<ArrowArray*>& struct_nodes, std::int64_t length,
               ArrowArray& batch, std::string& error) {
    std::map<ArrowArray*, FilledNode> filled;
    for (auto& plan : plans) {
        if (!fill_bulk_leaf(plan, length, filled, error)) {
            return false;
        }
    }
    // A struct node owns no buffers of its own -- its leaves were just filled above -- but Arrow still
    // needs its length, and validation checks it against every child's.
    for (auto* node : struct_nodes) {
        node->length = length;
        if (filled.find(node) == filled.end()) {
            node->null_count = 0;  // no leaf said it could be null
        }
    }
    batch.length = length;
    batch.null_count = 0;
    ArrowError arrow_error;
    if (ArrowArrayFinishBuildingDefault(&batch, &arrow_error) != NANOARROW_OK) {
        error = "failed to finish bulk-built batch: ";
        error += arrow_error.message;
        return false;
    }
    return true;
}

/// The row path drives nesting through ArrowArrayFinishElement on the ROOT only, so it builds no nested
/// arrays: a fixed_size_list, list or plain struct column in such a batch is refused rather than emitted
/// subtly malformed. (Struct-only batches take the bulk path and are fine.)
bool row_path_allowed(const std::vector<ColumnPlan>& plans, const std::vector<ArrowArray*>& struct_nodes,
                      std::string& error) {
    const bool has_fsl = std::any_of(plans.begin(), plans.end(), [](const ColumnPlan& plan) {
        return plan.kind == ColumnPlan::Kind::FixedSizeList || (plan.values != nullptr && !plan.values->layers.empty());
    });
    if (has_fsl) {
        error =
            "a fixed_size_list or list column cannot be read back in the same batch as a lance.blob.v2 column "
            "or a skipped logical field (the per-row append path does not build nested arrays)";
        return false;
    }
    if (!struct_nodes.empty()) {
        error =
            "a plain struct column cannot be read back in the same batch as a lance.blob.v2 column "
            "or a skipped logical field (the per-row append path drives nesting from the root only)";
        return false;
    }
    return true;
}

/// One column's value at `row` on the row path.
bool append_plan_row(ColumnPlan& plan, std::int64_t row, std::string& error) {
    const auto r = static_cast<std::size_t>(row);
    // A null value, in any column but a blob (whose own append handles it). Without this, every other
    // column of a batch with a blob column read its nulls back as values.
    if ((plan.kind == ColumnPlan::Kind::Variable || plan.kind == ColumnPlan::Kind::Fixed) &&
        !plan.values->validity.empty() && ((plan.values->validity[r / 8U] >> (r % 8U)) & 1U) == 0U) {
        if (ArrowArrayAppendNull(plan.array, 1) != NANOARROW_OK) {
            error = "failed to append a null";
            return false;
        }
        return true;
    }
    switch (plan.kind) {
        case ColumnPlan::Kind::Skip:
        case ColumnPlan::Kind::FixedSizeList:  // refused by row_path_allowed: this path builds no nested arrays
        case ColumnPlan::Kind::Dictionary:
            // Dictionary columns are filled only by the bulk path; refuse rather than leave the column
            // short in a batch that took this one.
            error = "column '" + plan.field->name +
                    "': a dictionary-encoded column cannot be read in the same batch as a skipped "
                    "logical field or a lance.blob.v2 column";
            return false;
        case ColumnPlan::Kind::Variable:
            return append_string_at_row(*plan.array, plan.values->variable, r, error);
        case ColumnPlan::Kind::Fixed:
            if (plan.values->fixed.size() < (r + 1U) * plan.width ||
                !append_fixed_fast(*plan.array, plan.values->fixed.data() + r * plan.width, plan.fmt, plan.width,
                                   error)) {
                error += " (fixed column decode)";
                return false;
            }
            return true;
        case ColumnPlan::Kind::Blob:
            return append_column_value_at_row(*plan.field, *plan.values, row, plan.dict, *plan.array, error,
                                              plan.blob_shape);
    }
    return true;
}

/// The row path, for batches with a skipped logical field: values appended row by row.
bool fill_row_by_row(std::vector<ColumnPlan>& plans, const std::vector<ArrowArray*>& struct_nodes,
                     std::int64_t length, ArrowArray& batch, std::string& error) {
    if (!row_path_allowed(plans, struct_nodes, error)) {
        return false;
    }
    if (ArrowArrayStartAppending(&batch) != NANOARROW_OK) {
        error = "failed to start batch append";
        return false;
    }
    for (std::int64_t row = 0; row < length; ++row) {
        for (auto& plan : plans) {
            if (!append_plan_row(plan, row, error)) {
                return false;
            }
        }
        if (ArrowArrayFinishElement(&batch) != NANOARROW_OK) {
            error = "failed to finish batch struct row";
            return false;
        }
    }
    if (ArrowArrayFinishBuildingDefault(&batch, nullptr) != NANOARROW_OK) {
        error = "failed to finish building batch";
        return false;
    }
    batch.length = length;
    return true;
}

bool build_batch_from_schema(const ArrowSchema& batch_schema, const LanceSchemaMapping& mapping,
                             std::unordered_map<std::int32_t, ColumnValues>& decoded_by_field_id,
                             const std::int64_t length, ArrowArray& batch, std::string& error) {
    if (ArrowArrayInitFromSchema(&batch, &batch_schema, nullptr) != NANOARROW_OK) {
        error = "failed to init batch array from schema";
        return false;
    }
    if (batch_schema.n_children <= 0) {
        error = "batch schema has no children";
        ArrowArrayRelease(&batch);
        return false;
    }
    const auto blob_uri_dicts = blob_uri_dictionaries(mapping);
    PlanCollector collector{mapping, decoded_by_field_id, blob_uri_dicts, {}, {}, {}};
    collector.plans.reserve(static_cast<std::size_t>(batch_schema.n_children));
    bool ok = true;
    for (int64_t c = 0; ok && c < batch_schema.n_children; ++c) {
        ok = collector.collect(batch_schema.children[c], batch.children[c], -1, {},
                               same_name_occurrence(&batch_schema, c));
        if (!ok) {
            error = collector.error;
        }
    }
    if (ok) {
        ok = bulk_fillable(collector.plans)
                 ? fill_bulk(collector.plans, collector.struct_nodes, length, batch, error)
                 : fill_row_by_row(collector.plans, collector.struct_nodes, length, batch, error);
    }
    if (!ok) {
        ArrowArrayRelease(&batch);
    }
    return ok;
}

/// One fragment, and which of its rows this read wants.
///
/// `skip`/`take` are how a row range reaches the decoder. A fragment the range does not touch at all
/// is never put in the plan, so it is never opened -- that, not the trimming, is where the saving is.
///
/// A fragment can hold SEVERAL data files, and they are not more rows: they are more COLUMNS of the
/// same rows. `add_columns` produces exactly that -- the computed column lands in a second file
/// beside the original. Treating each file as its own batch (which this used to do) silently dropped
/// every column after the first file's.
}  // namespace

bool decode_row_addr_treemap(const std::uint8_t* data, std::size_t size, RowAddrMask::Rows& rows,
                             std::string& error) {
    const auto invalid = [&](const char* why) {
        error = std::string("invalid row address mask: ") + why;
        return false;
    };
    if (size < 4U) {
        return invalid("truncated");
    }
    std::uint32_t count = 0;
    std::memcpy(&count, data, 4);
    std::size_t at = 4;
    std::vector<std::uint32_t> offsets;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (size - at < 8U) {
            return invalid("truncated");
        }
        std::uint32_t fragment = 0;
        std::uint32_t bytes = 0;
        std::memcpy(&fragment, data + at, 4);
        std::memcpy(&bytes, data + at + 4, 4);
        at += 8;
        if (bytes == 0U || size - at < bytes) {
            return invalid("a fragment's bitmap is missing or truncated");
        }
        offsets.clear();
        if (!roaring::decode(data + at, bytes, offsets, error)) {
            error = "invalid row address mask: " + error;
            return false;
        }
        at += bytes;
        auto& to = rows[fragment];
        to.insert(to.end(), offsets.begin(), offsets.end());
        std::sort(to.begin(), to.end());
        to.erase(std::unique(to.begin(), to.end()), to.end());
    }
    if (at != size) {
        return invalid("trailing bytes");
    }
    return true;
}

namespace {

struct PlannedFile {
    std::vector<pb::DataFile> files;
    /// The fragment's data overlays (oldest first); null when it has none.
    std::shared_ptr<const std::vector<DataOverlay>> overlays;
    std::uint64_t fragment_id = 0;
    pb::DeletionFile deletion_file;    // `present` false when the fragment has no deletions
    std::uint64_t physical_rows = 0;   // rows on disk, before deletions
    std::uint64_t rows = 0;            // LOGICAL rows: physical minus deleted. What a read returns.
    std::uint64_t skip = 0;            // logical rows to drop from the front
    std::uint64_t take = 0;            // logical rows to keep
    std::filesystem::path data_dir;    // where the data files are; empty: <dataset>/data
    std::filesystem::path deletions_dir;  // where the deletion file is (<dataset>/_deletions, or a base's)
    /// Where each data file is, by index, when the files are in different base paths (else empty and
    /// data_dir holds for all of them).
    std::vector<std::filesystem::path> file_dirs;
    /// A filtered read a scalar index answered: the only physical rows that may pass (ascending).
    std::shared_ptr<const std::vector<std::uint32_t>> candidates;
    /// A row-address mask: per physical row, 1 where the mask allows it. Null: no mask.
    std::shared_ptr<const std::vector<std::uint8_t>> mask_keep;
    /// With stable row ids: the fragment's row ids, by physical row. Null: a row's id is its address.
    std::shared_ptr<const RowIdSequence> row_ids;

    bool partial() const { return skip != 0U || take != rows; }
};

/// The directory of data file `index` of a planned fragment: its own base path's when the fragment's
/// files are spread over base paths, else the fragment's directory (<dataset>/data when it has none).
std::filesystem::path planned_file_dir(const std::filesystem::path& dataset_path, const PlannedFile& planned,
                                       std::size_t index) {
    if (index < planned.file_dirs.size()) {
        return planned.file_dirs[index];
    }
    return planned.data_dir.empty() ? dataset_path / "data" : planned.data_dir;
}

/// One column of one data file, as the fragment's read decodes it.
struct ColumnSource {
    std::filesystem::path path;
    const pb::Field* on_disk = nullptr;
    const pb::ColumnMetadata* metadata = nullptr;
    std::int32_t field_id = 0;
    std::size_t value_bytes = 0;  // as compaction and slicing count it
    std::uint64_t encoded_bytes = 0;
    /// Format 2.0, a leaf below a list (or a string stored as list<uint8>): the columns it needs
    /// besides its own. Null otherwise.
    std::shared_ptr<const v20::LeafContext> v20;
    /// Lance 2.1+ packed struct: a child of a struct whose fixed-width children are one column. The struct's
    /// on-disk field (its column is `metadata`) and this child's index among the struct's children. Null otherwise.
    const pb::Field* packed_parent = nullptr;
    std::size_t packed_child = 0;
    std::vector<PackedChild> packed_widths;  // every child's layout in the packed struct, in struct order
    /// A leaf under fixed_size_list<struct>s and structs alone (W1k4): its elements a row, the product of the
    /// lists' sizes. A take picks those elements for each row; 1 otherwise.
    std::uint64_t elements_per_row = 1;
};

/// The leaf rows a row of `field` holds: the sizes of the fixed_size_lists above it (multiplied), so a leaf
/// under fixed_size_list<struct> holds that many. Only the fixed_size_lists above the outermost list count: a
/// list makes the count of the items below it vary by row, and the pages of a column under a list count its
/// rows in the space the list's own layers are in. A fixed_size_list below a list is inside its items, so it
/// does not count. 1 when there is none.
std::uint64_t fixed_elements_per_row(const LanceSchemaMapping& mapping, const LanceField& field) {
    std::vector<const LanceField*> ancestors;  // innermost first
    for (auto parent = field.parent_id; parent >= 0;) {
        const auto* up = find_mapping_field(mapping, parent);
        if (up == nullptr) {
            return 1;
        }
        ancestors.push_back(up);
        parent = up->parent_id;
    }
    std::size_t above = 0;  // ancestors up to and including the outermost list are not counted
    for (std::size_t k = 0; k < ancestors.size(); ++k) {
        if (lance_logical_type_is_list(ancestors[k]->logical_type)) {
            above = k + 1U;
        }
    }
    std::uint64_t per_row = 1;
    for (std::size_t k = above; k < ancestors.size(); ++k) {
        std::string element;
        std::uint64_t items = 0;
        if (lance_fixed_size_list_parts(ancestors[k]->logical_type, element, items)) {
            per_row *= items;
        }
    }
    return per_row;
}

/// Format 2.0 gives every field a column of its own -- a struct's (which holds nothing: 2.0 structs
/// are never null) and a list's (its offsets) as well as each leaf's. nanolance reads leaves, so
/// those parents are no source; a leaf below a list carries the list columns above it instead.
bool is_parent_field(const LanceSchemaMapping& mapping, std::int32_t field_id) {
    return std::any_of(mapping.fields.begin(), mapping.fields.end(),
                       [&](const LanceField& f) { return f.parent_id == field_id; });
}

/// What a 2.0 leaf needs from its file besides its own column, or null when it needs nothing.
bool v20_leaf_context(const LanceSchemaMapping& mapping, const LanceField& leaf,
                      const std::unordered_map<std::int32_t, std::int32_t>& column_of,
                      const std::vector<pb::ColumnMetadata>& columns, std::int32_t leaf_column,
                      std::shared_ptr<const v20::LeafContext>& out, std::string& error) {
    out.reset();
    auto context = std::make_shared<v20::LeafContext>();
    std::vector<const LanceField*> chain;
    for (const auto* f = find_mapping_field(mapping, leaf.parent_id); f != nullptr;
         f = find_mapping_field(mapping, f->parent_id)) {
        chain.push_back(f);
        if (chain.size() > 64U) {
            error = "field '" + leaf.name + "' nests too deeply";
            return false;
        }
    }
    std::reverse(chain.begin(), chain.end());
    for (const auto* f : chain) {
        v20::Ancestor a;
        a.is_list = lance_logical_type_is_list(f->logical_type);
        a.name = f->name;
        if (a.is_list) {
            const auto it = column_of.find(f->id);
            if (it == column_of.end() || it->second < 0 || static_cast<std::size_t>(it->second) >= columns.size()) {
                error = "list '" + f->name + "' has no column in its data file";
                return false;
            }
            a.column = &columns[static_cast<std::size_t>(it->second)];
        }
        context->ancestors.push_back(std::move(a));
    }
    if (lance_field_is_variable_width(leaf.logical_type) && leaf_column >= 0 &&
        static_cast<std::size_t>(leaf_column) < columns.size() &&
        v20::column_is_list_encoded(columns[static_cast<std::size_t>(leaf_column)])) {
        if (static_cast<std::size_t>(leaf_column) + 1U >= columns.size()) {
            error = "column '" + leaf.name + "' is stored as a list of bytes but its bytes column is missing";
            return false;
        }
        context->binary_items = &columns[static_cast<std::size_t>(leaf_column) + 1U];
    }
    if (context->has_lists() || context->binary_items != nullptr) {
        out = std::move(context);
    }
    return true;
}

/// Format 2.0: a struct its writer packed into one column (field metadata `packed`). Its fields are
/// in no data file's field list; each is read out of the struct's column instead. Nothing to do for
/// any other parent field, which is read through its leaves.
bool v20_packed_struct_sources(const LanceSchemaMapping& mapping, const LanceField& parent,
                               const std::unordered_map<std::int32_t, std::int32_t>& column_of,
                               const std::filesystem::path& path, const pb::FileDescriptor& descriptor,
                               const std::vector<pb::ColumnMetadata>& columns, std::int32_t column_index,
                               const std::unordered_set<std::int32_t>* allowed_field_ids,
                               std::vector<ColumnSource>& out, std::string& error) {
    if (column_index < 0 || static_cast<std::size_t>(column_index) >= columns.size() ||
        !v20::column_is_packed_struct(columns[static_cast<std::size_t>(column_index)])) {
        return true;
    }
    int k = 0;
    for (const auto& child : mapping.fields) {
        if (child.parent_id != parent.id) {
            continue;
        }
        const int slot = k++;
        if (allowed_field_ids != nullptr && allowed_field_ids->count(child.id) == 0U) {
            continue;
        }
        if (is_parent_field(mapping, child.id)) {
            error = "packed struct '" + parent.name + "': its field '" + child.name + "' has fields of its own";
            return false;
        }
        const auto* on_disk = find_descriptor_field(descriptor, child.id);
        if (on_disk == nullptr) {
            error = "data file references unknown field id";
            return false;
        }
        std::shared_ptr<const v20::LeafContext> above;
        if (!v20_leaf_context(mapping, child, column_of, columns, column_index, above, error)) {
            return false;
        }
        auto context = above != nullptr ? std::make_shared<v20::LeafContext>(*above)
                                        : std::make_shared<v20::LeafContext>();
        context->packed_child = slot;
        ColumnSource source;
        source.path = path;
        source.on_disk = on_disk;
        source.metadata = &columns[static_cast<std::size_t>(column_index)];
        source.field_id = child.id;
        source.value_bytes = lance_logical_type_value_bytes(child.logical_type);
        source.v20 = std::move(context);
        for (const auto& page : source.metadata->pages) {
            for (const auto size : page.buffer_sizes) {
                source.encoded_bytes += size;
            }
        }
        out.push_back(std::move(source));
    }
    return true;
}

/// Lance 2.1+: a struct whose fixed-width children its writer packed into one column (`lance-encoding:packed`,
/// the column's pages PackedStruct). Each child is read out of the struct's column (decode_lance_packed_struct_child*).
/// A non-packed parent, or a column that is not packed, adds nothing: its leaves are read on their own.
bool column_is_packed_struct_v21(const EncodingsIo& io, const pb::ColumnMetadata& column,
                                 const std::string& logical_type, const std::vector<PackedChild>& children) {
    // Only a struct can be packed: a list has an item child too, and a constant list page can hold a value the
    // size of that child by chance (test_constant_layout_list_repdef_v2_2).
    return logical_type == "struct" && packed_struct_column(io, column, children);
}

/// Each direct child of a struct in the file's descriptor, in order: its layout in a packed struct. A fixed-width
/// child has its width in bytes; a variable-width one (utf8, binary) is variable, with 64-bit offsets when large.
/// A struct, a list or a fixed-size list is neither, which makes the parent not packed.
std::vector<PackedChild> descriptor_child_widths(const pb::FileDescriptor& descriptor, std::int32_t parent_id) {
    std::vector<PackedChild> widths;
    for (const auto& f : descriptor.fields) {
        if (f.parent_id != parent_id) {
            continue;
        }
        // lance_logical_type_value_bytes falls back to 8 for a type it does not know (a struct, a list), so only the
        // plain fixed-width primitives count as packable: anything else is 0, which makes the struct not packed.
        const auto& t = f.logical_type;
        std::string element;
        std::uint64_t items = 0;
        const bool plain = !t.empty() && t != "struct" && t != "bool" && !lance_logical_type_is_list(t) &&
                           !lance_field_is_variable_width(t) && !lance_fixed_size_list_parts(t, element, items);
        PackedChild child;
        if (plain) {
            child.bytes = static_cast<std::uint64_t>(lance_logical_type_value_bytes(t));
        } else if (lance_field_is_variable_width(t)) {
            child.variable = true;
            child.large = lance_logical_type_has_large_offsets(t);
        }
        widths.push_back(child);
    }
    return widths;
}

bool v21_packed_struct_sources(const LanceSchemaMapping& mapping, const LanceField& parent,
                               const std::filesystem::path& path, const pb::FileDescriptor& descriptor,
                               const pb::Field& parent_on_disk, const pb::ColumnMetadata& column,
                               const std::vector<PackedChild>& child_bytes,
                               const std::unordered_set<std::int32_t>* allowed_field_ids,
                               std::vector<ColumnSource>& out, std::string& error) {
    int k = 0;
    for (const auto& child : mapping.fields) {
        if (child.parent_id != parent.id) {
            continue;
        }
        const std::size_t slot = static_cast<std::size_t>(k++);
        if (allowed_field_ids != nullptr && allowed_field_ids->count(child.id) == 0U) {
            continue;
        }
        if (is_parent_field(mapping, child.id)) {
            error = "packed struct '" + parent.name + "': its field '" + child.name + "' has fields of its own";
            return false;
        }
        const auto* on_disk = find_descriptor_field(descriptor, child.id);
        if (on_disk == nullptr) {
            error = "data file references unknown field id";
            return false;
        }
        ColumnSource source;
        source.path = path;
        source.on_disk = on_disk;
        source.metadata = &column;
        source.field_id = child.id;
        source.value_bytes = lance_logical_type_value_bytes(child.logical_type);
        source.packed_parent = &parent_on_disk;
        source.packed_child = slot;
        source.packed_widths = child_bytes;
        for (const auto& page : column.pages) {
            for (const auto size : page.buffer_sizes) {
                source.encoded_bytes += size;
            }
        }
        out.push_back(std::move(source));
    }
    return true;
}

/// Format 2.1+, one data file field: when it is a struct whose column is packed, its children's sources go into
/// `out` and `packed` is set. A struct that is not packed is left to its leaves (`packed` clear, nothing added).
bool v21_packed_parent_sources(const LanceSchemaMapping& mapping, const pb::FileDescriptor& descriptor,
                               const std::filesystem::path& path, const std::vector<pb::ColumnMetadata>& metas,
                               std::int32_t field_id, std::int32_t column_index,
                               const std::unordered_set<std::int32_t>* allowed_field_ids,
                               std::vector<ColumnSource>& out, bool& packed, std::string& error) {
    packed = false;
    const auto* parent = find_mapping_field(mapping, field_id);
    if (parent == nullptr || !is_parent_field(mapping, field_id) || column_index < 0 ||
        static_cast<std::size_t>(column_index) >= metas.size()) {
        return true;
    }
    const auto widths = descriptor_child_widths(descriptor, field_id);
    if (!column_is_packed_struct_v21(DataFileIo(path), metas[static_cast<std::size_t>(column_index)],
                                   parent->logical_type, widths)) {
        return true;
    }
    packed = true;
    // A packed struct under lists (list<struct>) is read: the lists are its column's layers, as for any leaf below
    // them. One under a struct, or a map (a list of structs under a name), is not read yet.
    for (auto ancestor_id = parent->parent_id; ancestor_id >= 0;) {
        const auto* ancestor = find_mapping_field(mapping, ancestor_id);
        if (ancestor == nullptr || ancestor->logical_type == "map" || !lance_logical_type_is_list(ancestor->logical_type)) {
            error = "packed struct '" + parent->name + "' inside another struct is not read yet";
            return false;
        }
        ancestor_id = ancestor->parent_id;
    }
    const auto* on_disk_parent = find_descriptor_field(descriptor, field_id);
    if (on_disk_parent == nullptr) {
        error = "data file references unknown field id";
        return false;
    }
    return v21_packed_struct_sources(mapping, *parent, path, descriptor, *on_disk_parent,
                                     metas[static_cast<std::size_t>(column_index)], widths, allowed_field_ids, out,
                                     error);
}

/// A parallel read cuts a fragment into row ranges ("morsels") of at least this many encoded bytes,
/// decoded independently and returned as a batch each -- no concatenation afterwards.
/// NANOLANCE_MORSEL_KB overrides it (default 4096 of decode work: below that -- reads of a millisecond
/// or two -- waking threads and building more batches costs about what it saves; under 64 the tests'
/// setting, which cuts every page).
std::uint64_t morsel_min_bytes() {
    static const std::uint64_t bytes = [] {
        const char* env = std::getenv("NANOLANCE_MORSEL_KB");
        const auto kb = env == nullptr || *env == '\0' ? 4096ULL : std::strtoull(env, nullptr, 10);
        return std::max<std::uint64_t>(1U, kb) << 10U;
    }();
    return bytes;
}

/// Physical row ranges covering [first, end): one with a single thread or a small read; otherwise up
/// to two per thread, cut at page boundaries of the column holding the most bytes (so it is split
/// with no page decoded twice) -- or, when its pages can give up row ranges (lance_page_row_addressable),
/// evenly. A page no cut can avoid is decoded by every morsel it overlaps, so a plan that would decode
/// over a quarter more than the whole is halved until it does not: a column of a few large pages
/// is not worth splitting.
std::vector<std::pair<std::uint64_t, std::uint64_t>> plan_morsels(const std::vector<ColumnSource>& columns,
                                                                  std::uint64_t first, std::uint64_t end) {
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> single{{first, end}};
    const auto threads = parallel::threads();
    if (threads <= 1U || end - first < 2U || columns.empty()) {
        return single;
    }
    // A 2.0 leaf below a list is decoded whole (its pages count items, not rows), so cutting the
    // rows would decode it once per morsel.
    if (std::any_of(columns.begin(), columns.end(), [](const ColumnSource& c) { return c.v20 != nullptr; })) {
        return single;
    }
    struct PageInfo {
        std::uint64_t begin = 0;
        std::uint64_t end = 0;
        std::uint64_t bytes = 0;
        std::uint64_t items = 0;  // values it decodes to
        std::uint32_t lists = 0;  // list layers to unravel
        std::uint64_t whole = 0;  // what decoding it whole costs: its bytes, or a constant's expansion
        bool addressable = false;
    };
    std::vector<std::vector<PageInfo>> pages(columns.size());
    std::uint64_t range_bytes = 0;  // encoded bytes of the pages the range touches
    std::size_t heaviest = 0;
    std::uint64_t heaviest_bytes = 0;
    for (std::size_t c = 0; c < columns.size(); ++c) {
        std::uint64_t row = 0;
        std::uint64_t column_bytes = 0;
        for (const auto& page : columns[c].metadata->pages) {
            PageInfo info;
            info.begin = row;
            info.end = row + page.length;
            row = info.end;
            if (info.end <= first || info.begin >= end) {
                continue;
            }
            for (const auto size : page.buffer_sizes) {
                info.bytes += size;
            }
            info.addressable = lance_page_row_addressable(page);
            info.items = lance_page_items(page);
            info.lists = lance_page_list_depth(page);
            info.whole = std::max(info.bytes, lance_page_expanded_bytes(page));
            column_bytes += info.bytes;
            pages[c].push_back(info);
        }
        range_bytes += column_bytes;
        if (column_bytes > heaviest_bytes) {
            heaviest_bytes = column_bytes;
            heaviest = c;
        }
    }
    // Work: per page, its encoded bytes or what it decodes to, whichever is more -- bit-packed small
    // integers decode to four or eight times their size, a page of dictionary-coded strings to many
    // times its (value count x the value width; a string counts as 32 bytes -- dictionary lookup or
    // FSST expansion, an offset, the bytes -- which is about what one costs to decode against an int).
    std::uint64_t work = 0;
    for (std::size_t c = 0; c < columns.size(); ++c) {
        // The values' own type (a list column's items), as the decoder sees it.
        const auto& leaf_type = columns[c].on_disk->logical_type;
        const std::uint64_t per_value = lance_field_is_variable_width(leaf_type)
                                            ? 32U
                                            : std::max<std::uint64_t>(1U, lance_logical_type_value_bytes(leaf_type));
        for (const auto& page : pages[c]) {
            const auto rows = std::max<std::uint64_t>(1U, page.end - page.begin);
            const auto rows_here = std::min(end, page.end) - std::max(first, page.begin);
            // A list page also costs its levels to unravel, per list layer, whatever its items'
            // width -- and has a level for every row, empty lists included.
            const auto units = page.lists != 0U ? std::max(page.items, rows) : page.items;
            const auto weight = page.lists != 0U ? std::max<std::uint64_t>(per_value, 32U * page.lists) : per_value;
            work += std::max({page.bytes, units * rows_here / rows * weight, page.whole * rows_here / rows});
        }
    }
    const bool test_setting = morsel_min_bytes() < (std::uint64_t{64} << 10U);
    // The tests' setting cuts through any page; four morsels give every page a first, middle and last
    // cut. More only multiply what each morsel decodes whole -- a chunk of a dictionary page is
    // expanded by every morsel it overlaps (16 morsels of a 171 MB chunk took 2.9 GB).
    auto want = std::min<std::uint64_t>(test_setting ? 4U : 2U * threads, work / morsel_min_bytes());

    // What a plan decodes: every overlapped page, whole unless it is row-addressable -- and a whole
    // constant page costs what it expands to, which a page that small on disk would otherwise hide.
    const auto cost = [&](const std::vector<std::pair<std::uint64_t, std::uint64_t>>& plan) {
        double total = 0;
        for (const auto& column : pages) {
            for (const auto& page : column) {
                for (const auto& [a, b] : plan) {
                    const auto lo = std::max(a, page.begin);
                    const auto hi = std::min(b, page.end);
                    if (lo < hi) {
                        total += page.addressable ? static_cast<double>(page.bytes) * static_cast<double>(hi - lo) /
                                                        static_cast<double>(page.end - page.begin)
                                                  : static_cast<double>(page.whole);
                    }
                }
            }
        }
        return total;
    };
    const auto& spine = pages[heaviest];
    const bool spine_addressable =
        std::all_of(spine.begin(), spine.end(), [](const PageInfo& p) { return p.addressable; });
    const double whole_cost = cost(single);
    // Nor into many whole decodes of one large page: each morsel holds its own copy at once (16
    // morsels of a 300 MB constant page took 4.7 GB).
    constexpr double kTestExtraDecode = 64.0 * 1024.0 * 1024.0;
    for (; want > 1U; want /= 2U) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> plan;
        std::uint64_t at = first;
        for (std::uint64_t k = 1; k < want; ++k) {
            std::uint64_t cut = first + (end - first) * k / want;
            if (!spine_addressable && !test_setting) {
                // The page boundary nearest the k-th share of the heaviest column's bytes.
                const auto target = heaviest_bytes * k / want;
                std::uint64_t acc = 0;
                cut = 0;
                for (const auto& page : spine) {
                    acc += page.bytes;
                    if (acc >= target) {
                        cut = page.end;
                        break;
                    }
                }
            }
            if (cut > at && cut < end) {
                plan.emplace_back(at, cut);
                at = cut;
            }
        }
        plan.emplace_back(at, end);
        // Morsels under 64 KiB are a test setting: cut evenly, through any page, while what the cuts
        // decode twice stays small; otherwise a plan may decode at most a quarter more than one read.
        const double planned = plan.size() > 1U ? cost(plan) : 0.0;
        if (plan.size() > 1U && (test_setting ? planned - whole_cost <= kTestExtraDecode
                                              : planned <= 1.25 * std::max(static_cast<double>(range_bytes),
                                                                           whole_cost))) {
            return plan;
        }
    }
    return single;
}

/// One fragment's rows as Arrow batches: one batch, or with several threads one per morsel.

/// Which of Lance's row identity columns a read adds after the data columns.
struct RowIdColumns {
    bool row_id = false;       // `_rowid`
    bool row_address = false;  // `_rowaddr`

    bool any() const { return row_id || row_address; }
};

/// What a scan filters by: `expr` (null for no filter), bound to `schema`, reading the columns `ids`.
/// The fields a read wants that no data file of the fragment holds: columns added to the schema
/// after the fragment was written (pylance's add_columns with a pa.field writes no data). They read
/// as nulls, as in Lance.
std::vector<const LanceField*> fields_missing_from(const PlannedFile& planned, const LanceSchemaMapping& mapping,
                                                   const std::unordered_set<std::int32_t>* allowed_field_ids,
                                                   const std::vector<ColumnSource>& sources) {
    std::unordered_set<std::int32_t> held;
    for (const auto& file : planned.files) {
        held.insert(file.fields.begin(), file.fields.end());
    }
    for (const auto& source : sources) {  // a 2.0 packed struct's fields, which no file lists
        held.insert(source.field_id);
    }
    std::vector<const LanceField*> missing;
    for (const auto& f : mapping.fields) {
        const bool blob = f.parent_id == -1 && f.extension_name == "lance.blob.v2";  // one column, its parts none
        if ((f.column_index < 0 && !blob) || held.count(f.id) != 0U ||
            (allowed_field_ids != nullptr && allowed_field_ids->count(f.id) == 0U)) {
            continue;
        }
        missing.push_back(&f);
    }
    return missing;
}

/// `rows` nulls of `field`'s type. A field under structs or lists whose whole top-level column the
/// fragment lacks (an append of part of the schema, a column added later) reads as Lance reads it:
/// the outermost ancestor null in every row, and the levels below it empty or null.
bool null_column_values(const LanceField& field, const LanceSchemaMapping& mapping,
                        const std::vector<const LanceField*>& missing, std::uint64_t rows, ColumnValues& out,
                        std::string& error) {
    out = ColumnValues{};
    // The ancestors, outermost first, and whether every leaf under the outermost is missing.
    std::vector<const LanceField*> ancestors;
    for (std::int32_t id = field.parent_id; id >= 0;) {
        const auto it = std::find_if(mapping.fields.begin(), mapping.fields.end(),
                                     [&](const LanceField& f) { return f.id == id; });
        if (it == mapping.fields.end()) {
            break;
        }
        ancestors.insert(ancestors.begin(), &*it);
        id = it->parent_id;
    }
    if (!ancestors.empty()) {
        std::unordered_set<std::int32_t> under{ancestors.front()->id};
        bool whole = true;
        for (const auto& f : mapping.fields) {
            if (under.count(f.parent_id) == 0U) {
                continue;
            }
            under.insert(f.id);
            if (f.column_index >= 0 &&
                std::find(missing.begin(), missing.end(), &f) == missing.end()) {
                whole = false;  // a sibling has data: the struct stands, this field alone is null
            }
        }
        if (whole) {
            std::uint64_t length = rows;
            for (const auto* a : ancestors) {
                ColumnValues::NestedLayer layer;
                layer.is_list = a->logical_type != "struct";
                layer.length = length;
                layer.validity.assign(static_cast<std::size_t>((length + 7U) / 8U), 0U);
                layer.null_count = length;
                if (layer.is_list) {
                    layer.offsets.assign(static_cast<std::size_t>(length + 1U), 0);
                    length = 0;  // a null list holds no items
                }
                out.layers.push_back(std::move(layer));
            }
            rows = length;
        }
    }
    out.rows = rows;
    out.validity.assign(static_cast<std::size_t>((rows + 7U) / 8U), 0U);
    out.null_count = rows;
    if (field.extension_name == "lance.blob.v2") {
        out.kind = ColumnValues::Kind::BlobV2External;
        out.blob_v2.row_packed_sizes.assign(static_cast<std::size_t>(rows), 0U);
        return true;
    }
    if (lance_field_is_variable_width(field.logical_type)) {
        out.kind = ColumnValues::Kind::VariableWidth;
        out.variable.large = lance_logical_type_has_large_offsets(field.logical_type);
        out.variable.offsets.assign(static_cast<std::size_t>(rows + 1U) * (out.variable.large ? 8U : 4U), 0U);
        return true;
    }
    const auto width = lance_logical_type_value_bytes(field.logical_type);
    if (width == 0U || field.logical_type == "struct" || field.logical_type.rfind("list", 0) == 0 ||
        field.logical_type.rfind("large_list", 0) == 0) {
        error = "column '" + field.name + "' has no data in this fragment, and nulls of type " +
                field.logical_type + " are not read yet";
        return false;
    }
    out.kind = ColumnValues::Kind::FixedWidth;
    out.fixed.assign(static_cast<std::size_t>(rows) * width, 0U);
    std::string element;
    std::uint64_t items = 0;
    if (lance_fixed_size_list_parts(field.logical_type, element, items)) {
        out.items_per_row = items;
    }
    return true;
}

struct FilterSpec {
    const expr::Expression* expr = nullptr;
    const ArrowSchema* schema = nullptr;
    const std::vector<std::int32_t>* ids = nullptr;
};

/// A row's address: its fragment in the high 32 bits, its offset in the fragment's data files (deleted
/// rows counted) in the low. Without stable row ids it is also the row's id.
std::uint64_t row_address(std::uint64_t fragment_id, std::uint64_t offset) {
    return (fragment_id << 32U) | offset;
}

bool make_u64_array(const std::vector<std::uint64_t>& values, ArrowArray& out, std::string& error) {
    if (ArrowArrayInitFromType(&out, NANOARROW_TYPE_UINT64) != NANOARROW_OK) {
        error = "failed to allocate a row id column";
        return false;
    }
    auto* data = ArrowArrayBuffer(&out, 1);
    if (ArrowBufferAppend(data, values.data(), static_cast<std::int64_t>(values.size() * sizeof(std::uint64_t))) !=
        NANOARROW_OK) {
        ArrowArrayRelease(&out);
        error = "failed to fill a row id column";
        return false;
    }
    out.length = static_cast<std::int64_t>(values.size());
    out.null_count = 0;
    if (ArrowArrayFinishBuildingDefault(&out, nullptr) != NANOARROW_OK) {
        ArrowArrayRelease(&out);
        error = "failed to finish a row id column";
        return false;
    }
    return true;
}

/// Replace `batch` (a struct array) by one with the row identity columns of `physical` (offsets in
/// fragment `fragment_id`) after its own. `batch.release` null means a batch without data columns.
bool add_row_id_columns(ArrowArray& batch, std::int64_t length, std::uint64_t fragment_id,
                        const std::vector<std::uint64_t>& physical, const RowIdColumns& ids,
                        const RowIdSequence* stable_ids, std::string& error) {
    std::vector<std::uint64_t> addresses(physical.size());
    for (std::size_t i = 0; i < physical.size(); ++i) {
        addresses[i] = row_address(fragment_id, physical[i]);
    }
    std::vector<std::uint64_t> row_ids;
    if (ids.row_id && stable_ids != nullptr) {
        if (!stable_ids->select(physical, row_ids)) {
            error = "a row of fragment " + std::to_string(fragment_id) + " has no row id";
            return false;
        }
    }
    const std::vector<std::uint64_t>& id_values = stable_ids != nullptr ? row_ids : addresses;
    const auto own = batch.release == nullptr ? 0 : batch.n_children;
    const auto extra = static_cast<std::int64_t>(ids.row_id) + static_cast<std::int64_t>(ids.row_address);
    ArrowArray out{};
    if (ArrowArrayInitFromType(&out, NANOARROW_TYPE_STRUCT) != NANOARROW_OK ||
        ArrowArrayAllocateChildren(&out, own + extra) != NANOARROW_OK) {
        if (out.release != nullptr) {
            ArrowArrayRelease(&out);
        }
        error = "failed to allocate a batch with row ids";
        return false;
    }
    for (std::int64_t c = 0; c < own; ++c) {
        ArrowArrayMove(batch.children[c], out.children[c]);
    }
    auto next = own;
    if (ids.row_id && !make_u64_array(id_values, *out.children[next++], error)) {
        ArrowArrayRelease(&out);
        return false;
    }
    if (ids.row_address && !make_u64_array(addresses, *out.children[next++], error)) {
        ArrowArrayRelease(&out);
        return false;
    }
    out.length = length;
    out.null_count = 0;
    if (batch.release != nullptr) {
        ArrowArrayRelease(&batch);
    }
    batch = out;
    return true;
}

/// `schema` with the row identity columns after its own fields.
bool add_row_id_fields(ArrowSchema& schema, const RowIdColumns& ids, std::string& error) {
    ArrowSchema out{};
    ArrowSchemaInit(&out);
    const auto own = schema.n_children;
    const auto extra = static_cast<std::int64_t>(ids.row_id) + static_cast<std::int64_t>(ids.row_address);
    if (ArrowSchemaSetTypeStruct(&out, own + extra) != NANOARROW_OK ||
        ArrowSchemaSetMetadata(&out, schema.metadata) != NANOARROW_OK) {
        ArrowSchemaRelease(&out);
        error = "failed to allocate a schema with row ids";
        return false;
    }
    for (std::int64_t c = 0; c < own; ++c) {
        ArrowSchemaRelease(out.children[c]);
        ArrowSchemaMove(schema.children[c], out.children[c]);
    }
    auto next = own;
    for (const char* name : {"_rowid", "_rowaddr"}) {
        if ((name[4] == 'i' && !ids.row_id) || (name[4] == 'a' && !ids.row_address)) {
            continue;
        }
        auto* child = out.children[next++];
        if (ArrowSchemaSetType(child, NANOARROW_TYPE_UINT64) != NANOARROW_OK ||
            ArrowSchemaSetName(child, name) != NANOARROW_OK) {
            ArrowSchemaRelease(&out);
            error = "failed to add a row id field";
            return false;
        }
        // Nullable, as pylance declares them, though they never hold a null.
    }
    ArrowSchemaRelease(&schema);
    ArrowSchemaMove(&out, &schema);
    return true;
}

/// Keep the decoded rows (`take` of them, the missing fields among them as nulls) that `filter`
/// passes: every column compacted, `physical_rows` too when `track_rows`. `out_rows` is what is left.
bool filter_decoded_rows(const FilterSpec& filter, const LanceSchemaMapping& mapping,
                         const std::vector<ColumnSource>& columns, const std::vector<const LanceField*>& missing,
                         std::unordered_map<std::int32_t, ColumnValues>& by_field, std::uint64_t take, bool track_rows,
                         std::vector<std::uint64_t>& physical_rows, std::uint64_t& out_rows, std::string& why) {
    const auto n_columns = columns.size();
    out_rows = take;
    // Evaluate on copies of the filter's columns (building a batch consumes its inputs), then drop the
    // rows that do not pass from every column.
    std::unordered_map<std::int32_t, ColumnValues> copies;
    for (const auto id : *filter.ids) {
        const auto it = by_field.find(id);
        if (it != by_field.end()) {
            copies.emplace(id, it->second);
        }
    }
    std::vector<std::uint8_t> pass;
    if (filter.schema->n_children == 0) {
        ArrowArray empty{};
        if (ArrowArrayInitFromSchema(&empty, filter.schema, nullptr) != NANOARROW_OK) {
            why = "failed to build the filter batch";
            return false;
        }
        empty.length = static_cast<std::int64_t>(take);
        const bool ok = filter.expr->filter(empty, pass, why);
        ArrowArrayRelease(&empty);
        if (!ok) {
            return false;
        }
    } else {
        ArrowArray probe{};
        if (!build_batch_from_schema(*filter.schema, mapping, copies, static_cast<std::int64_t>(take), probe, why)) {
            return false;
        }
        const bool ok = filter.expr->filter(probe, pass, why);
        ArrowArrayRelease(&probe);
        if (!ok) {
            return false;
        }
    }
    out_rows = static_cast<std::uint64_t>(std::count(pass.begin(), pass.end(), 1U));
    if (out_rows == take) {
        return true;
    }
    for (std::size_t c = 0; c < n_columns; ++c) {
        if (!compact_column_values(by_field[columns[c].field_id], pass, take, columns[c].value_bytes, why)) {
            return false;
        }
    }
    for (const auto* field : missing) {
        if (!null_column_values(*field, mapping, missing, out_rows, by_field[field->id], why)) {
            return false;
        }
    }
    if (track_rows) {
        std::vector<std::uint64_t> kept;
        kept.reserve(static_cast<std::size_t>(out_rows));
        for (std::size_t r = 0; r < physical_rows.size(); ++r) {
            if (pass[r] != 0U) {
                kept.push_back(physical_rows[r]);
            }
        }
        physical_rows = std::move(kept);
    }
    return true;
}

bool read_candidate_rows(const std::filesystem::path& dataset_path, const PlannedFile& planned,
                         const LanceSchemaMapping& mapping, const ArrowSchema& batch_schema,
                         std::vector<ArrowArray>& out, std::string& error,
                         const std::unordered_set<std::int32_t>* allowed_field_ids, const RowIdColumns& ids,
                         const FilterSpec& filter);

/// The overlay values a fragment read needs: for each overlaid column, each overlay covering it, newest
/// first, with its decoded values (Lance's resolution order: higher committed_version wins, then the
/// later overlay in the fragment's list).
struct FragmentOverlays {
    struct Layer {
        std::uint64_t version = 0;
        std::size_t order = 0;
        const std::vector<std::uint32_t>* offsets = nullptr;
        ColumnValues values;
    };
    std::unordered_map<std::int32_t, std::vector<Layer>> by_field;
};

bool load_fragment_overlays(const std::filesystem::path& dataset_path, const PlannedFile& planned,
                            const std::vector<ColumnSource>& columns, FragmentOverlays& out, std::string& error) {
    out.by_field.clear();
    if (planned.overlays == nullptr) {
        return true;
    }
    for (const auto& column : columns) {
        for (std::size_t k = 0; k < planned.overlays->size(); ++k) {
            const auto& overlay = (*planned.overlays)[k];
            const auto& file = overlay.data_file;
            const auto at = std::find(file.fields.begin(), file.fields.end(), column.field_id);
            if (at == file.fields.end()) {
                continue;
            }
            const auto i = static_cast<std::size_t>(at - file.fields.begin());
            if (i >= file.column_indices.size()) {
                error = "data overlay field/column index mismatch";
                return false;
            }
            const auto jailed = safe_join_under(dataset_path / "data", file.path);
            if (!jailed) {
                error = "data overlay path escapes the dataset directory";
                return false;
            }
            pb::FileDescriptor descriptor;
            std::vector<pb::ColumnMetadata> metadatas;
            LanceDataFileFooterLayout layout{};
            if (!read_lance_data_file_footer_and_descriptor(*jailed, descriptor, layout, error) ||
                !read_lance_data_file_column_metadatas(*jailed, layout, metadatas, error)) {
                return false;
            }
            const auto column_index = file.column_indices[i];
            if (layout.is_v2_0() || column_index < 0 || static_cast<std::size_t>(column_index) >= metadatas.size()) {
                error = "data overlay file " + file.path + " is not a Lance 2.1+ file with that column";
                return false;
            }
            const auto* on_disk = on_disk_field(descriptor, file, i, column.field_id, column.on_disk->name);
            if (on_disk == nullptr) {
                error = "data overlay file " + file.path + " has no field " + std::to_string(column.field_id);
                return false;
            }
            FragmentOverlays::Layer layer;
            layer.version = overlay.committed_version;
            layer.order = k;
            layer.offsets = &overlay.offsets_for(i);
            const DataFileIo io(*jailed);
            if (!decode_lance_physical_column(io, *on_disk, metadatas[static_cast<std::size_t>(column_index)],
                                              layer.values, error)) {
                return false;
            }
            out.by_field[column.field_id].push_back(std::move(layer));
        }
    }
    for (auto& [field, layers] : out.by_field) {
        std::sort(layers.begin(), layers.end(), [](const FragmentOverlays::Layer& a, const FragmentOverlays::Layer& b) {
            return a.version != b.version ? a.version > b.version : a.order > b.order;
        });
    }
    return true;
}

/// Put the overlays' values in place of the data files' in `by_field`: `rows` decoded rows, row `r`
/// at physical offset `physical(r)`. Deleted rows are dropped afterwards, so their overlay values die.
template <typename Physical>
bool apply_fragment_overlays(const FragmentOverlays& overlays, const std::vector<ColumnSource>& columns,
                             std::unordered_map<std::int32_t, ColumnValues>& by_field, std::uint64_t rows,
                             Physical physical, std::string& error) {
    for (const auto& column : columns) {
        const auto it = overlays.by_field.find(column.field_id);
        if (it == overlays.by_field.end()) {
            continue;
        }
        const auto& layers = it->second;
        std::vector<RowPick> picks(static_cast<std::size_t>(rows));
        bool any = false;
        // The rows a read decodes are in ascending physical order (a morsel's range, a take's sorted rows): then
        // each overlay's sorted offsets are merged with them once, oldest overlay first so the newest wins (layer
        // 0). One binary search per row and overlay made a scan of a 1M-row fragment with 10 overlays 5x slower
        // than pylance's.
        bool ascending = true;
        for (std::uint64_t r = 1; r < rows && ascending; ++r) {
            ascending = physical(r - 1U) < physical(r);
        }
        if (ascending && rows != 0U) {
            const auto first = physical(0);
            const auto last = physical(rows - 1U);
            const bool dense = last - first == rows - 1U;  // one physical range: a row is its offset's distance
            for (std::size_t l = layers.size(); l-- > 0;) {
                const auto& offsets = *layers[l].offsets;
                auto at = std::lower_bound(offsets.begin(), offsets.end(), first);
                const auto end = std::upper_bound(at, offsets.end(), last);
                std::uint64_t r = 0;
                for (; at != end; ++at) {
                    // The next row at or past this offset: a jump when the rows are one physical range.
                    if (dense) {
                        r = *at - first;
                    } else {
                        while (r < rows && physical(r) < *at) {
                            ++r;
                        }
                    }
                    if (r < rows && physical(r) == *at) {
                        picks[static_cast<std::size_t>(r)] = {static_cast<std::int32_t>(l),
                                                              static_cast<std::uint64_t>(at - offsets.begin())};
                        any = true;
                    }
                }
            }
        } else {
            for (std::uint64_t r = 0; r < rows; ++r) {
                const auto p = physical(r);
                for (std::size_t l = 0; l < layers.size(); ++l) {
                    const auto& offsets = *layers[l].offsets;
                    const auto found = std::lower_bound(offsets.begin(), offsets.end(), p);
                    if (found != offsets.end() && *found == p) {
                        picks[static_cast<std::size_t>(r)] = {static_cast<std::int32_t>(l),
                                                              static_cast<std::uint64_t>(found - offsets.begin())};
                        any = true;
                        break;
                    }
                }
            }
        }
        if (!any) {
            continue;
        }
        std::vector<const ColumnValues*> sources;
        for (const auto& layer : layers) {
            sources.push_back(&layer.values);
        }
        if (!merge_column_rows(by_field[column.field_id], rows, column.value_bytes, picks, sources, error)) {
            return false;
        }
    }
    return true;
}

bool read_data_file_batches(const std::filesystem::path& dataset_path, const PlannedFile& planned,
                            const LanceSchemaMapping& mapping, const ArrowSchema& batch_schema,
                            std::vector<ArrowArray>& out, std::string& error,
                            const std::unordered_set<std::int32_t>* allowed_field_ids = nullptr,
                            const RowIdColumns& ids = {}, const FilterSpec& filter = {}) {
    if (planned.files.empty()) {
        error = "fragment has no data files";
        return false;
    }
    if (planned.candidates != nullptr && filter.expr != nullptr && !planned.partial()) {
        return read_candidate_rows(dataset_path, planned, mapping, batch_schema, out, error, allowed_field_ids, ids,
                                   filter);
    }
    // Late materialization: a filter that reads fewer columns than the read returns is evaluated on
    // its own columns first; when few rows pass, only those rows of the other columns are decoded.
    if (filter.expr != nullptr && filter.schema->n_children != 0 && !planned.partial()) {
        std::unordered_set<std::int32_t> filter_only(filter.ids->begin(), filter.ids->end());
        const bool more = std::any_of(mapping.fields.begin(), mapping.fields.end(), [&](const LanceField& f) {
            return filter_only.count(f.id) == 0U && (allowed_field_ids == nullptr || allowed_field_ids->count(f.id) != 0U);
        });
        if (more) {
            std::vector<ArrowArray> passed;
            RowIdColumns addresses;
            addresses.row_address = true;
            if (!read_data_file_batches(dataset_path, planned, mapping, *filter.schema, passed, error, &filter_only,
                                        addresses, filter)) {
                return false;
            }
            auto rows = std::make_shared<std::vector<std::uint32_t>>();
            for (auto& b : passed) {
                const ArrowArray* addr = b.children[b.n_children - 1];
                const auto* v = static_cast<const std::uint64_t*>(addr->buffers[1]) + addr->offset;
                for (std::int64_t r = 0; r < addr->length; ++r) {
                    rows->push_back(static_cast<std::uint32_t>(v[r] & 0xFFFFFFFFULL));
                }
                ArrowArrayRelease(&b);
            }
            if (rows->empty()) {
                return true;
            }
            if (rows->size() * 8U < planned.physical_rows) {
                PlannedFile narrowed = planned;
                narrowed.candidates = std::move(rows);
                return read_candidate_rows(dataset_path, narrowed, mapping, batch_schema, out, error,
                                           allowed_field_ids, ids, filter);
            }
        }
    }

    // One batch is one read operation, so each data file it touches is validated once here rather
    // than once per page buffer (see DataFileReadScope).
    const DataFileReadScope read_scope;

    // One fragment -- however many files its columns are split across.
    struct OpenFile {
        pb::FileDescriptor descriptor;
        std::vector<pb::ColumnMetadata> columns;
    };
    std::vector<OpenFile> files(planned.files.size());
    std::vector<ColumnSource> columns;
    std::int64_t length = -1;
    for (std::size_t f = 0; f < planned.files.size(); ++f) {
        const auto& data_file = planned.files[f];
        // data_file.path is attacker-controlled (it comes out of the untrusted manifest). Confine it
        // under <dataset>/data/ so a hostile ".."/absolute path can't make the reader open a file
        // outside the dataset. The writer only ever stores a bare filename here, so legitimate
        // datasets are unaffected.
        const auto jailed = safe_join_under(planned_file_dir(dataset_path, planned, f), data_file.path);
        if (!jailed) {
            error = "data file path escapes the dataset directory";
            return false;
        }
        const auto& path = *jailed;
        auto& open = files[f];
        LanceDataFileFooterLayout layout{};
        if (!read_lance_data_file_footer_and_descriptor(path, open.descriptor, layout, error)) {
            return false;
        }
        if (!read_lance_data_file_column_metadatas(path, layout, open.columns, error)) {
            return false;
        }
        if (data_file.fields.size() != data_file.column_indices.size()) {
            error = "data file field/column index mismatch";
            return false;
        }
        const bool v20_file = layout.is_v2_0();
        std::unordered_map<std::int32_t, std::int32_t> column_of;
        for (std::size_t i = 0; v20_file && i < data_file.fields.size(); ++i) {
            column_of.emplace(data_file.fields[i], data_file.column_indices[i]);
        }
        // Every file of a fragment describes the SAME rows. A disagreement means the manifest and the
        // files are out of step, and merging them would silently pad or truncate a column.
        if (length < 0) {
            length = static_cast<std::int64_t>(open.descriptor.length);
        } else if (static_cast<std::uint64_t>(length) != open.descriptor.length) {
            error = "data files within one fragment disagree on their row count";
            return false;
        }

        for (std::size_t i = 0; i < data_file.fields.size(); ++i) {
            const auto field_id = data_file.fields[i];
            // Skip columns not in the projection (if one is set), and columns the schema no longer
            // has: a dropped column's data stays in the files it was written to.
            if (find_mapping_field(mapping, field_id) == nullptr) continue;
            if (is_parent_field(mapping, field_id)) {  // read through its leaves
                if (v20_file) {
                    if (!v20_packed_struct_sources(mapping, *find_mapping_field(mapping, field_id), column_of, path,
                                                   open.descriptor, open.columns, data_file.column_indices[i],
                                                   allowed_field_ids, columns, error)) {
                        return false;
                    }
                    continue;
                }
                bool packed = false;
                if (!v21_packed_parent_sources(mapping, open.descriptor, path, open.columns, field_id,
                                               data_file.column_indices[i], allowed_field_ids, columns, packed,
                                               error)) {
                    return false;
                }
                if (packed) {
                    continue;
                }
            }
            if (allowed_field_ids && !allowed_field_ids->count(field_id)) continue;
            if (lance_field_is_empty_struct(*find_mapping_field(mapping, field_id), mapping)) continue;  // nothing to decode

            const auto column_index = data_file.column_indices[i];
            if (column_index < 0 || static_cast<std::size_t>(column_index) >= open.columns.size()) {
                error = "data file column index out of range";
                return false;
            }
            const auto* on_disk =
                on_disk_field(open.descriptor, data_file, i, field_id, find_mapping_field(mapping, field_id)->name);
            if (on_disk == nullptr) {
                error = "data file references unknown field id";
                return false;
            }
            ColumnSource source;
            source.path = path;
            source.on_disk = on_disk;
            source.metadata = &open.columns[static_cast<std::size_t>(column_index)];
            source.field_id = field_id;
            const auto* field = find_mapping_field(mapping, field_id);
            source.value_bytes = field == nullptr ? 0U : lance_logical_type_value_bytes(field->logical_type);
            if (v20_file && field != nullptr &&
                !v20_leaf_context(mapping, *field, column_of, open.columns, column_index, source.v20, error)) {
                return false;
            }
            if (!v20_file && field != nullptr) {
                source.elements_per_row = fixed_elements_per_row(mapping, *field);
            }
            for (const auto& page : source.metadata->pages) {
                for (const auto size : page.buffer_sizes) {
                    source.encoded_bytes += size;
                }
            }
            columns.push_back(std::move(source));
        }
    }
    const auto physical = static_cast<std::uint64_t>(length);
    const auto missing = fields_missing_from(planned, mapping, allowed_field_ids, columns);

    // Deletions first, then the row range: a range is expressed in LOGICAL row numbers, which only
    // exist once the deleted rows are gone.
    std::vector<std::uint8_t> keep;  // empty: no deletions
    if (planned.deletion_file.present) {
        if (physical != planned.physical_rows) {
            error = "data file holds " + std::to_string(length) +
                    " rows but the manifest claims " + std::to_string(planned.physical_rows) +
                    "; refusing to apply a deletion vector against rows that do not line up";
            return false;
        }
        std::vector<std::uint32_t> deleted;
        if (!read_deletion_vector(planned.deletions_dir, planned.fragment_id, planned.deletion_file, deleted, error)) {
            return false;
        }
        keep.assign(static_cast<std::size_t>(physical), 1U);
        for (const auto row : deleted) {
            if (row >= physical) {
                error = "deletion file names row " + std::to_string(row) + " but the fragment holds " +
                        std::to_string(length);
                return false;
            }
            keep[row] = 0U;
        }
    }
    auto logical = keep.empty() ? physical
                                : static_cast<std::uint64_t>(std::count(keep.begin(), keep.end(), 1U));
    // The plan's skip/take came from the MANIFEST's per-fragment row count, while the rows are here in
    // the data file. If the two disagree, the arithmetic that decided which files to skip was wrong,
    // and a silently misaligned row range is exactly the failure this must not have.
    if ((planned.partial() || !keep.empty()) && logical != planned.rows) {
        error = "data file holds " + std::to_string(logical) + " rows but the manifest claims " +
                std::to_string(planned.rows) + "; refusing to guess which rows a range covers";
        return false;
    }
    if (planned.mask_keep != nullptr) {
        // A row-address mask excludes rows the way deletions do: the rows it allows are the rows here.
        if (planned.mask_keep->size() != physical) {
            error = "row address mask covers " + std::to_string(planned.mask_keep->size()) + " rows but the data "
                    "file holds " + std::to_string(length);
            return false;
        }
        if (keep.empty()) {
            keep = *planned.mask_keep;
        } else {
            for (std::size_t r = 0; r < keep.size(); ++r) {
                keep[r] &= (*planned.mask_keep)[r];
            }
        }
        logical = static_cast<std::uint64_t>(std::count(keep.begin(), keep.end(), 1U));
    }
    const auto want_first = planned.partial() ? planned.skip : 0U;
    const auto want_end = planned.partial() ? planned.skip + planned.take : logical;
    // The physical rows holding logical rows [want_first, want_end).
    std::uint64_t phys_first = want_first;
    std::uint64_t phys_end = want_end;
    std::vector<std::uint64_t> logical_before;  // with deletions: logical rows before each physical row
    if (!keep.empty()) {
        logical_before.resize(static_cast<std::size_t>(physical) + 1U, 0U);
        for (std::size_t r = 0; r < keep.size(); ++r) {
            logical_before[r + 1U] = logical_before[r] + keep[r];
        }
        phys_first = static_cast<std::uint64_t>(
            std::upper_bound(logical_before.begin(), logical_before.end(), want_first) - logical_before.begin() - 1);
        phys_end = want_end == 0U ? 0U
                                  : static_cast<std::uint64_t>(std::lower_bound(logical_before.begin(),
                                                                                logical_before.end(), want_end) -
                                                               logical_before.begin());
        phys_end = std::max(phys_end, phys_first);
    }
    const auto morsels = plan_morsels(columns, phys_first, phys_end);
    work_stats::add(work_stats::counters().fragment_reads, 1U);
    work_stats::add(work_stats::counters().read_morsels, morsels.size());
    const bool whole = morsels.size() == 1U && phys_first == 0U && phys_end == physical;

    // Decode: every (morsel, column) is its own task.
    const auto n_columns = columns.size();
    std::vector<ColumnValues> decoded(morsels.size() * n_columns);
    std::vector<std::string> errors(decoded.size());
    parallel::for_each(decoded.size(), [&](std::size_t t) {
        const auto& morsel = morsels[t / n_columns];
        const auto& c = columns[t % n_columns];
        const DataFileIo io(c.path);
        if (c.v20 != nullptr) {
            if (whole) {
                v20::decode_column(io, *c.on_disk, *c.metadata, c.v20.get(), decoded[t], errors[t]);
            } else {
                v20::decode_column_range(io, *c.on_disk, *c.metadata, c.v20.get(), morsel.first,
                                         morsel.second - morsel.first, c.value_bytes, decoded[t], errors[t]);
            }
        } else if (c.packed_parent != nullptr) {
            if (whole) {
                decode_lance_packed_struct_child(io, *c.packed_parent, *c.metadata, c.packed_widths, c.packed_child,
                                                 decoded[t], errors[t]);
            } else {
                decode_lance_packed_struct_child_range(io, *c.packed_parent, *c.metadata, c.packed_widths,
                                                       c.packed_child, morsel.first, morsel.second - morsel.first,
                                                       c.value_bytes, decoded[t], errors[t]);
            }
        } else if (whole) {
            decode_lance_physical_column(io, *c.on_disk, *c.metadata, decoded[t], errors[t]);
        } else {
            // A leaf under fixed_size_list<struct>s holds elements_per_row elements a row (W1k4).
            decode_lance_physical_column_range(io, *c.on_disk, *c.metadata, morsel.first * c.elements_per_row,
                                               (morsel.second - morsel.first) * c.elements_per_row, c.value_bytes,
                                               decoded[t], errors[t]);
        }
    });
    for (const auto& e : errors) {
        if (!e.empty()) {
            error = e;
            return false;
        }
    }
    FragmentOverlays overlays;
    if (!load_fragment_overlays(dataset_path, planned, columns, overlays, error)) {
        return false;
    }

    // Each morsel: its overlays, its deletions, its part of the range, its batch.
    std::vector<ArrowArray> batches(morsels.size(), ArrowArray{});
    std::vector<std::uint8_t> built(morsels.size(), 0U);
    std::vector<std::string> batch_errors(morsels.size());
    parallel::for_each(morsels.size(), [&](std::size_t k) {
        auto& why = batch_errors[k];
        const auto [p0, p1] = morsels[k];
        std::uint64_t rows = p1 - p0;
        std::uint64_t logical_first = p0;
        std::unordered_map<std::int32_t, ColumnValues> by_field;
        for (std::size_t c = 0; c < n_columns; ++c) {
            by_field.emplace(columns[c].field_id, std::move(decoded[k * n_columns + c]));
        }
        if (!overlays.by_field.empty() &&
            !apply_fragment_overlays(overlays, columns, by_field, p1 - p0,
                                     [p0 = p0](std::uint64_t r) { return p0 + r; }, why)) {
            return;
        }
        if (!keep.empty()) {
            const std::vector<std::uint8_t> part(keep.begin() + static_cast<std::ptrdiff_t>(p0),
                                                 keep.begin() + static_cast<std::ptrdiff_t>(p1));
            for (std::size_t c = 0; c < n_columns; ++c) {
                if (!compact_column_values(by_field[columns[c].field_id], part, p1 - p0, columns[c].value_bytes,
                                           why)) {
                    return;
                }
            }
            logical_first = logical_before[p0];
            rows = logical_before[p1] - logical_first;
        }
        const auto lo = std::max(logical_first, want_first);
        const auto hi = std::min(logical_first + rows, want_end);
        if (hi <= lo && !(morsels.size() == 1U)) {
            return;  // nothing of the range here
        }
        const auto take = hi > lo ? hi - lo : 0U;
        if (lo != logical_first || take != rows) {
            for (std::size_t c = 0; c < n_columns; ++c) {
                if (!slice_column_values(by_field[columns[c].field_id], lo - logical_first, take, rows,
                                         columns[c].value_bytes, why)) {
                    return;
                }
            }
        }
        for (const auto* field : missing) {
            if (!null_column_values(*field, mapping, missing, take, by_field[field->id], why)) {
                return;
            }
        }
        std::vector<std::uint64_t> physical_rows;
        if (ids.any()) {
            // The physical rows of this batch: the morsel's rows that survive deletion, then the range.
            physical_rows.reserve(static_cast<std::size_t>(take));
            std::uint64_t logical_row = logical_first;
            for (std::uint64_t p = p0; p < p1 && physical_rows.size() < take; ++p) {
                if (!keep.empty() && keep[p] == 0U) {
                    continue;
                }
                if (logical_row++ >= lo) {
                    physical_rows.push_back(p);
                }
            }
        }
        std::uint64_t out_rows = take;
        if (filter.expr != nullptr) {
            if (!filter_decoded_rows(filter, mapping, columns, missing, by_field, take, ids.any(), physical_rows,
                                     out_rows, why)) {
                return;
            }
            if (out_rows == 0U) {
                return;  // nothing of this morsel passes
            }
        }
        if (batch_schema.n_children != 0 &&
            !build_batch_from_schema(batch_schema, mapping, by_field, static_cast<std::int64_t>(out_rows), batches[k],
                                     why)) {
            return;
        }
        if (ids.any() && !add_row_id_columns(batches[k], static_cast<std::int64_t>(out_rows), planned.fragment_id,
                                             physical_rows, ids, planned.row_ids.get(), why)) {
            return;
        }
        built[k] = 1U;
    });
    bool ok = true;
    for (std::size_t k = 0; k < morsels.size(); ++k) {
        if (!batch_errors[k].empty() && ok) {
            error = batch_errors[k];
            ok = false;
        }
    }
    for (std::size_t k = 0; k < morsels.size(); ++k) {
        if (built[k] == 0U) {
            continue;
        }
        if (ok) {
            out.push_back(batches[k]);
        } else if (batches[k].release != nullptr) {
            ArrowArrayRelease(&batches[k]);
        }
    }
    return ok;
}

/// A data file's parsed footer, descriptor and column metadata, kept for take(): a shuffled epoch calls
/// take once per mini-batch, and re-reading and re-parsing a file's page table every time (4,890 pages
/// for the Speech Commands waveforms) cost more than decoding the rows. Keyed by path, file size and
/// modification time -- Lance never rewrites a data file in place, a new version writes new files --
/// and bounded, so a long-running loader over many datasets does not grow without limit.
struct CachedFileMetadata {
    pb::FileDescriptor descriptor;
    LanceDataFileFooterLayout layout{};
    std::vector<pb::ColumnMetadata> columns;
};

bool cached_file_metadata(const std::filesystem::path& path, std::shared_ptr<const CachedFileMetadata>& out,
                          std::string& error) {
    struct Entry {
        std::uint64_t size = 0;
        std::int64_t mtime = 0;
        std::shared_ptr<const CachedFileMetadata> metadata;
    };
    static std::mutex mutex;
    static std::unordered_map<std::string, Entry> cache;
    constexpr std::size_t kMaxFiles = 256U;
    std::uint64_t size = 0;
    std::int64_t mtime = 0;
    const bool known = data_file_identity(path, size, mtime);
    const auto key = utf8::string_of(path);
    if (known) {
        const std::lock_guard<std::mutex> lock(mutex);
        const auto it = cache.find(key);
        if (it != cache.end() && it->second.size == size && it->second.mtime == mtime) {
            out = it->second.metadata;
            return true;
        }
    }
    auto fresh = std::make_shared<CachedFileMetadata>();
    if (!read_lance_data_file_footer_and_descriptor(path, fresh->descriptor, fresh->layout, error) ||
        !read_lance_data_file_column_metadatas(path, fresh->layout, fresh->columns, error)) {
        return false;
    }
    out = fresh;
    if (known) {
        const std::lock_guard<std::mutex> lock(mutex);
        if (cache.size() >= kMaxFiles) {
            cache.clear();
        }
        cache[key] = Entry{size, mtime, fresh};
    }
    return true;
}

/// One fragment's share of a take: `logical` are its requested rows, ascending, fragment-local and
/// counted without the deleted ones. Deleted rows are mapped out first, then every projected column
/// decodes just those physical rows (decode_lance_physical_column_rows).
/// The physical offsets (deleted rows counted) of a fragment's `logical` rows (ascending).
bool physical_rows_of(const PlannedFile& planned,
                      const std::vector<std::uint64_t>& logical, std::vector<std::uint64_t>& physical,
                      std::string& error) {
    physical.clear();
    physical.reserve(logical.size());
    if (!planned.deletion_file.present) {
        physical = logical;
        return true;
    }
    std::vector<std::uint32_t> deleted;
    if (!read_deletion_vector(planned.deletions_dir, planned.fragment_id, planned.deletion_file, deleted, error)) {
        return false;
    }
    std::sort(deleted.begin(), deleted.end());
    std::size_t d = 0;
    std::uint64_t next_logical = 0;
    std::size_t want = 0;
    for (std::uint64_t row = 0; row < planned.physical_rows && want < logical.size(); ++row) {
        while (d < deleted.size() && deleted[d] < row) {
            ++d;
        }
        if (d < deleted.size() && deleted[d] == row) {
            continue;
        }
        if (next_logical == logical[want]) {
            physical.push_back(row);
            ++want;
        }
        ++next_logical;
    }
    if (physical.size() != logical.size()) {
        error = "fragment " + std::to_string(planned.fragment_id) + " has fewer rows than the take asks for";
        return false;
    }
    return true;
}

/// Decode the rows at `physical` (offsets in the fragment's data files, ascending), by field; the
/// fields the files lack as nulls (listed in `missing`).
bool decode_data_file_rows(const std::filesystem::path& dataset_path, const PlannedFile& planned,
                           const LanceSchemaMapping& mapping, const std::vector<std::uint64_t>& physical,
                           const std::unordered_set<std::int32_t>* allowed_field_ids, std::vector<ColumnSource>& columns,
                           std::vector<const LanceField*>& missing,
                           std::unordered_map<std::int32_t, ColumnValues>& decoded_by_field_id, std::string& error) {
    if (planned.files.empty()) {
        error = "fragment has no data files";
        return false;
    }
    const DataFileReadScope read_scope;

    // The columns to take, then taken side by side (each is its own file reads and decode).
    std::vector<std::shared_ptr<const CachedFileMetadata>> files;
    columns.clear();
    for (std::size_t f = 0; f < planned.files.size(); ++f) {
        const auto& data_file = planned.files[f];
        const auto jailed = safe_join_under(planned_file_dir(dataset_path, planned, f), data_file.path);
        if (!jailed) {
            error = "data file path escapes the dataset directory";
            return false;
        }
        const auto& path = *jailed;
        std::shared_ptr<const CachedFileMetadata> file;
        if (!cached_file_metadata(path, file, error)) {
            return false;
        }
        files.push_back(file);
        const auto& descriptor = file->descriptor;
        const auto& column_metadatas = file->columns;
        if (descriptor.length != planned.physical_rows) {
            error = "data file holds " + std::to_string(descriptor.length) + " rows but the manifest claims " +
                    std::to_string(planned.physical_rows);
            return false;
        }
        if (data_file.fields.size() != data_file.column_indices.size()) {
            error = "data file field/column index mismatch";
            return false;
        }
        const bool v20_file = file->layout.is_v2_0();
        std::unordered_map<std::int32_t, std::int32_t> column_of;
        for (std::size_t i = 0; v20_file && i < data_file.fields.size(); ++i) {
            column_of.emplace(data_file.fields[i], data_file.column_indices[i]);
        }
        for (std::size_t i = 0; i < data_file.fields.size(); ++i) {
            const auto field_id = data_file.fields[i];
            if (find_mapping_field(mapping, field_id) == nullptr) continue;
            if (is_parent_field(mapping, field_id)) {  // read through its leaves
                if (v20_file) {
                    if (!v20_packed_struct_sources(mapping, *find_mapping_field(mapping, field_id), column_of, path,
                                                   descriptor, column_metadatas, data_file.column_indices[i],
                                                   allowed_field_ids, columns, error)) {
                        return false;
                    }
                    continue;
                }
                bool packed = false;
                if (!v21_packed_parent_sources(mapping, descriptor, path, column_metadatas, field_id,
                                               data_file.column_indices[i], allowed_field_ids, columns, packed,
                                               error)) {
                    return false;
                }
                if (packed) {
                    continue;
                }
            }
            if (allowed_field_ids && !allowed_field_ids->count(field_id)) continue;
            if (lance_field_is_empty_struct(*find_mapping_field(mapping, field_id), mapping)) continue;  // nothing to decode
            const auto column_index = data_file.column_indices[i];
            if (column_index < 0 || static_cast<std::size_t>(column_index) >= column_metadatas.size()) {
                error = "data file column index out of range";
                return false;
            }
            const auto* on_disk =
                on_disk_field(descriptor, data_file, i, field_id, find_mapping_field(mapping, field_id)->name);
            if (on_disk == nullptr) {
                error = "data file references unknown field id";
                return false;
            }
            const auto* field = find_mapping_field(mapping, field_id);
            ColumnSource source;
            source.path = path;
            source.on_disk = on_disk;
            source.metadata = &column_metadatas[static_cast<std::size_t>(column_index)];
            source.field_id = field_id;
            source.value_bytes = field == nullptr ? 0U : lance_logical_type_value_bytes(field->logical_type);
            if (v20_file && field != nullptr &&
                !v20_leaf_context(mapping, *field, column_of, column_metadatas, column_index, source.v20, error)) {
                return false;
            }
            if (!v20_file && field != nullptr) {
                source.elements_per_row = fixed_elements_per_row(mapping, *field);
            }
            columns.push_back(std::move(source));
        }
    }
    std::vector<ColumnValues> decoded(columns.size());
    std::vector<std::string> errors(columns.size());
    parallel::for_each(columns.size(), [&](std::size_t c) {
        const auto& source = columns[c];
        const DataFileIo io(source.path);
        if (source.v20 != nullptr) {
            v20::decode_column_rows(io, *source.on_disk, *source.metadata, source.v20.get(), physical,
                                    source.value_bytes, decoded[c], errors[c]);
        } else if (source.packed_parent != nullptr) {
            decode_lance_packed_struct_child_rows(io, *source.packed_parent, *source.metadata, source.packed_widths,
                                                  source.packed_child, physical, source.value_bytes, decoded[c],
                                                  errors[c]);
        } else if (source.elements_per_row > 1U) {
            // Each picked row is its elements in the leaf column (W1k4).
            std::vector<std::uint64_t> elements;
            elements.reserve(physical.size() * source.elements_per_row);
            for (const auto row : physical) {
                for (std::uint64_t e = 0; e < source.elements_per_row; ++e) {
                    elements.push_back(row * source.elements_per_row + e);
                }
            }
            decode_lance_physical_column_rows(io, *source.on_disk, *source.metadata, elements,
                                              source.value_bytes, decoded[c], errors[c]);
        } else {
            decode_lance_physical_column_rows(io, *source.on_disk, *source.metadata, physical,
                                              source.value_bytes, decoded[c], errors[c]);
        }
    });
    decoded_by_field_id.clear();
    for (std::size_t c = 0; c < columns.size(); ++c) {
        if (!errors[c].empty()) {
            error = errors[c];
            return false;
        }
        decoded_by_field_id.emplace(columns[c].field_id, std::move(decoded[c]));
    }
    FragmentOverlays overlays;
    if (!load_fragment_overlays(dataset_path, planned, columns, overlays, error) ||
        (!overlays.by_field.empty() &&
         !apply_fragment_overlays(overlays, columns, decoded_by_field_id, physical.size(),
                                  [&](std::uint64_t r) { return physical[static_cast<std::size_t>(r)]; }, error))) {
        return false;
    }
    missing = fields_missing_from(planned, mapping, allowed_field_ids, columns);
    for (const auto* field : missing) {
        if (!null_column_values(*field, mapping, missing, physical.size(), decoded_by_field_id[field->id], error)) {
            return false;
        }
    }
    return true;
}

/// Decode the rows at `physical` (offsets in the fragment's data files, ascending) into one batch.
bool take_from_data_file(const std::filesystem::path& dataset_path, const PlannedFile& planned,
                         const LanceSchemaMapping& mapping, const ArrowSchema& batch_schema,
                         const std::vector<std::uint64_t>& physical, ArrowArray& batch, std::string& error,
                         const std::unordered_set<std::int32_t>* allowed_field_ids) {
    std::vector<ColumnSource> columns;
    std::vector<const LanceField*> missing;
    std::unordered_map<std::int32_t, ColumnValues> decoded_by_field_id;
    return decode_data_file_rows(dataset_path, planned, mapping, physical, allowed_field_ids, columns, missing,
                                 decoded_by_field_id, error) &&
           build_batch_from_schema(batch_schema, mapping, decoded_by_field_id,
                                   static_cast<std::int64_t>(physical.size()), batch, error);
}

/// A filtered read of the rows an index left (planned.candidates): those not deleted are decoded
/// and filtered like any others, as one batch.
bool read_candidate_rows(const std::filesystem::path& dataset_path, const PlannedFile& planned,
                         const LanceSchemaMapping& mapping, const ArrowSchema& batch_schema,
                         std::vector<ArrowArray>& out, std::string& error,
                         const std::unordered_set<std::int32_t>* allowed_field_ids, const RowIdColumns& ids,
                         const FilterSpec& filter) {
    std::vector<std::uint64_t> physical;
    physical.reserve(planned.candidates->size());
    std::vector<std::uint32_t> deleted;
    if (planned.deletion_file.present &&
        !read_deletion_vector(planned.deletions_dir, planned.fragment_id, planned.deletion_file, deleted, error)) {
        return false;
    }
    std::sort(deleted.begin(), deleted.end());
    for (const auto row : *planned.candidates) {
        if (row < planned.physical_rows && !std::binary_search(deleted.begin(), deleted.end(), row)) {
            physical.push_back(row);
        }
    }
    work_stats::add(work_stats::counters().fragment_reads, 1U);
    if (physical.empty()) {
        return true;
    }
    std::vector<ColumnSource> columns;
    std::vector<const LanceField*> missing;
    std::unordered_map<std::int32_t, ColumnValues> by_field;
    if (!decode_data_file_rows(dataset_path, planned, mapping, physical, allowed_field_ids, columns, missing, by_field,
                               error)) {
        return false;
    }
    std::uint64_t out_rows = 0;
    if (!filter_decoded_rows(filter, mapping, columns, missing, by_field, physical.size(), ids.any(), physical,
                             out_rows, error)) {
        return false;
    }
    if (out_rows == 0U) {
        return true;
    }
    ArrowArray batch{};
    if (batch_schema.n_children != 0 &&
        !build_batch_from_schema(batch_schema, mapping, by_field, static_cast<std::int64_t>(out_rows), batch, error)) {
        return false;
    }
    if (ids.any() &&
        !add_row_id_columns(batch, static_cast<std::int64_t>(out_rows), planned.fragment_id, physical, ids,
                           planned.row_ids.get(), error)) {
        if (batch.release != nullptr) {
            ArrowArrayRelease(&batch);
        }
        return false;
    }
    out.push_back(batch);
    return true;
}

/// ArrowSchemaRelease dereferences `release` unconditionally, and releasing sets it to null, so
/// calling it twice on the same schema jumps through a null pointer. Every failure path below leaves
/// the schema released exactly once by going through here.
void release_schema_if_held(ArrowSchema& schema) {
    if (schema.release != nullptr) {
        ArrowSchemaRelease(&schema);
    }
}

// Release out_schema and every ArrowArray already pushed into out_batches, then clear out_batches. Used
// on every failure path after the loop has started building batches, so a mid-read error (a later
// fragment/data-file fails to decode) can't leak the batches successfully built before it.
void release_partial_read(ArrowSchema& out_schema, std::vector<ArrowArray>& out_batches) {
    release_schema_if_held(out_schema);
    for (auto& batch : out_batches) {
        ArrowArrayRelease(&batch);
    }
    out_batches.clear();
}

}  // namespace

namespace {

/// Everything a read needs after the manifest has been parsed: where the data files are, how the
/// on-disk fields map to Arrow, and (for a projected read) which field ids survive.
///
/// This exists because the eager read, the projected eager read and the stream below are all the same
/// two steps -- open, then walk the data files -- and were three copies of the first step. The stream
/// needs to keep that state alive between `next()` calls, which is what made the duplication worth
/// removing rather than adding a fourth copy.
struct ReadPlan {
    std::filesystem::path dataset_path;
    LanceSchemaMapping mapping;
    std::vector<PlannedFile> files;  // flattened in fragment-id order, range-filtered
    std::unordered_set<std::int32_t> allowed_ids;
    bool projected = false;
    RowIdColumns ids;
    /// With row id columns: the schema of the data columns alone, which batches are built against
    /// before the row ids are added. Null otherwise (the output schema is the data schema).
    std::shared_ptr<ArrowSchema> data_schema;
    /// A filter: the expression (bound to filter_schema, the struct of the columns it reads) and the
    /// field ids of those columns. With a filter, the request's row range applies to the rows that
    /// pass (post_range), not to the dataset's.
    std::shared_ptr<expr::Expression> filter;
    std::shared_ptr<ArrowSchema> filter_schema;
    std::vector<std::int32_t> filter_ids;
    bool has_post_range = false;
    LanceRowRange post_range;

    const std::unordered_set<std::int32_t>* allowed() const { return projected ? &allowed_ids : nullptr; }
    FilterSpec filter_spec() const {
        return FilterSpec{filter.get(), filter_schema.get(), &filter_ids};
    }
    const ArrowSchema& batch_schema(const ArrowSchema& out_schema) const {
        return data_schema ? *data_schema : out_schema;
    }
};

bool load_request_manifest(const std::filesystem::path& dataset_path, const LanceScanRequest& request,
                           pb::Manifest& manifest, std::string& error) {
    if (request.has_version) {
        return load_manifest_version(dataset_path, request.version, manifest, error);
    }
    std::uint64_t version = 0;
    return load_latest_manifest(dataset_path, manifest, version, error);
}

bool open_read_plan_from_manifest(const std::filesystem::path& dataset_path, pb::Manifest& manifest,
                                  const LanceScanRequest& request, ReadPlan& plan, ArrowSchema& out_schema,
                                  std::string& error);

/// Parse the manifest and build the Arrow schema. `column_names` null means every column.
bool open_read_plan(const std::filesystem::path& dataset_path, const LanceScanRequest& request, ReadPlan& plan,
                    ArrowSchema& out_schema, std::string& error) {
    pb::Manifest manifest{};
    if (!load_request_manifest(dataset_path, request, manifest, error)) {
        release_schema_if_held(out_schema);
        return false;
    }
    return open_read_plan_from_manifest(dataset_path, manifest, request, plan, out_schema, error);
}

/// The fragment's data directory (`out`), and each file's when they differ (`file_dirs`, else empty).
bool fragment_data_dirs(const std::filesystem::path& dataset_path, const std::vector<BasePath>& bases,
                        const pb::DataFragment& fragment, std::filesystem::path& out,
                        std::vector<std::filesystem::path>& file_dirs, std::string& error) {
    std::vector<std::filesystem::path> dirs(fragment.files.size());
    for (std::size_t i = 0; i < fragment.files.size(); ++i) {
        if (!data_file_dir(dataset_path, bases, fragment.files[i], dirs[i], error)) {
            return false;
        }
    }
    out = dirs.empty() ? std::filesystem::path() : dirs.front();
    if (std::any_of(dirs.begin(), dirs.end(), [&](const std::filesystem::path& d) { return d != out; })) {
        file_dirs = std::move(dirs);
    }
    return true;
}

/// The state of one read plan being built (see open_read_plan_from_manifest). Each step below fills in
/// one part of it and returns false with `error` set on a refusal.
struct ReadPlanBuild {
    const std::filesystem::path& dataset_path;
    pb::Manifest& manifest;
    const LanceScanRequest& request;
    ReadPlan& plan;
    ArrowSchema& out_schema;
    std::string& error;

    ReadPlanBuild(const std::filesystem::path& dataset, pb::Manifest& man, const LanceScanRequest& req,
                  ReadPlan& out_plan, ArrowSchema& schema, std::string& err)
        : dataset_path(dataset), manifest(man), request(req), plan(out_plan), out_schema(schema), error(err) {}

    bool stable_row_ids = false;
    LanceSchemaMapping full_mapping;
    std::unordered_set<std::int32_t> output_ids;
    std::unordered_set<std::int32_t> filter_ids;
    LanceSchemaMapping output_mapping;
    IndexCandidates candidates;
    std::vector<pb::DataFragment> fragments;
    std::vector<BasePath> bases;
    bool has_mask = false;
    bool ranged = false;
};

/// The top-level field called `name`; with `fold`, the one that matches it ignoring case, if exactly one does.
const LanceField* root_field(const LanceSchemaMapping& mapping, const std::string& name, bool fold) {
    for (const auto& f : mapping.fields) {
        if (f.parent_id != -1) {
            continue;
        }
        if (f.name == name) {
            return &f;
        }
    }
    if (!fold) {
        return nullptr;
    }
    const LanceField* found = nullptr;
    for (const auto& f : mapping.fields) {
        if (f.parent_id == -1 && f.name.size() == name.size() &&
            std::equal(f.name.begin(), f.name.end(), name.begin(), [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            })) {
            if (found != nullptr) {
                return nullptr;
            }
            found = &f;
        }
    }
    return found;
}

/// A top-level column and ALL its descendants go into `into`: a struct column is only meaningful together
/// with the children that hold its data.
void add_field_subtree(const LanceSchemaMapping& mapping, std::int32_t root, std::unordered_set<std::int32_t>& into) {
    std::vector<std::int32_t> queue = {root};
    while (!queue.empty()) {
        const auto id = queue.back();
        queue.pop_back();
        into.insert(id);
        for (const auto& f : mapping.fields) {
            if (f.parent_id == id) {
                queue.push_back(f.id);
            }
        }
    }
}

/// The plan's dataset, the row ids it returns, and the manifest's mapping of every field.
bool start_read_plan(ReadPlanBuild& c) {
    c.plan.dataset_path = c.dataset_path;
    c.plan.ids.row_id = c.request.with_row_id;
    c.plan.ids.row_address = c.request.with_row_address;
    if (c.request.columns != nullptr && c.request.columns->empty() && !c.plan.ids.any()) {
        c.error = "a read must name at least one column";
        return false;
    }
    c.stable_row_ids = (c.manifest.reader_feature_flags & pb::kFlagStableRowIds) != 0U;
    return lance_schema_mapping_from_manifest(c.manifest, c.full_mapping, c.error);
}

/// The projected columns, each with all its descendants.
bool select_output_columns(ReadPlanBuild& c) {
    if (c.request.columns == nullptr) {
        return true;
    }
    for (const auto& col_name : *c.request.columns) {
        const LanceField* root = root_field(c.full_mapping, col_name, false);
        if (root == nullptr) {
            c.error = "projected column '" + col_name + "' not found in schema";
            return false;
        }
        add_field_subtree(c.full_mapping, root->id, c.output_ids);
    }
    return true;
}

/// The filter, and the columns it reads: decoded too, even when not returned.
bool select_filter_columns(ReadPlanBuild& c) {
    if (c.request.filter == nullptr || c.request.filter->empty()) {
        return true;
    }
    auto parsed = std::make_shared<expr::Expression>();
    if (!expr::Expression::parse(*c.request.filter, *parsed, c.error)) {
        return false;
    }
    for (const auto& name : parsed->columns()) {
        const LanceField* root = root_field(c.full_mapping, name, true);
        if (root == nullptr && name.find('.') != std::string::npos) {
            root = root_field(c.full_mapping, name.substr(0, name.find('.')), true);
        }
        if (root == nullptr) {
            c.error = "filter column '" + name + "' not found in schema";
            return false;
        }
        add_field_subtree(c.full_mapping, root->id, c.filter_ids);
    }
    c.plan.filter = std::move(parsed);
    return true;
}

/// The fields the plan decodes (the projection and the filter's) and the fields it returns.
bool project_mappings(ReadPlanBuild& c) {
    if (c.request.columns == nullptr) {
        c.output_mapping = c.full_mapping;
        c.plan.mapping = std::move(c.full_mapping);
        return true;
    }
    c.plan.projected = true;
    c.plan.allowed_ids = c.output_ids;
    c.plan.allowed_ids.insert(c.filter_ids.begin(), c.filter_ids.end());
    for (const auto& f : c.full_mapping.fields) {
        if (c.plan.allowed_ids.count(f.id) != 0U) {
            c.plan.mapping.fields.push_back(f);
        }
        if (c.output_ids.count(f.id) != 0U) {
            c.output_mapping.fields.push_back(f);
        }
    }
    return true;
}

/// Builds the filter's own schema from the filter columns and binds the filter to it.
bool bind_filter(ReadPlanBuild& c) {
    if (!c.plan.filter) {
        return true;
    }
    LanceSchemaMapping filter_mapping;
    for (const auto& f : c.plan.mapping.fields) {
        if (c.filter_ids.count(f.id) != 0U) {
            filter_mapping.fields.push_back(f);
            c.plan.filter_ids.push_back(f.id);
        }
    }
    c.plan.filter_schema = std::shared_ptr<ArrowSchema>(new ArrowSchema{}, [](ArrowSchema* schema) {
        release_schema_if_held(*schema);
        delete schema;
    });
    ArrowSchemaInit(c.plan.filter_schema.get());
    if (filter_mapping.fields.empty()) {
        if (ArrowSchemaSetTypeStruct(c.plan.filter_schema.get(), 0) != NANOARROW_OK) {
            c.error = "failed to build the filter schema";
            return false;
        }
    } else if (!build_schema_from_mapping(filter_mapping, *c.plan.filter_schema, c.error)) {
        return false;
    }
    return c.plan.filter->bind(*c.plan.filter_schema, c.error);
}

/// The schema the read returns, its dataset metadata, and (with row ids) the copy the data is read into.
bool build_output_schema(ReadPlanBuild& c) {
    ArrowSchema& out = c.out_schema;
    if (c.output_mapping.fields.empty()) {
        ArrowSchemaInit(&out);
        if (ArrowSchemaSetTypeStruct(&out, 0) != NANOARROW_OK) {
            c.error = "failed to build an empty schema";
            return false;
        }
    } else if (!build_schema_from_mapping(c.output_mapping, out, c.error, c.request.blob_handling)) {
        return false;
    }
    if (!set_dataset_schema_metadata(out, c.manifest, c.error)) {
        return false;
    }
    if (!c.plan.ids.any()) {
        return true;
    }
    c.plan.data_schema = std::shared_ptr<ArrowSchema>(new ArrowSchema{}, [](ArrowSchema* schema) {
        release_schema_if_held(*schema);
        delete schema;
    });
    if (ArrowSchemaDeepCopy(&out, c.plan.data_schema.get()) != NANOARROW_OK ||
        !add_row_id_fields(out, c.plan.ids, c.error)) {
        if (c.error.empty()) {
            c.error = "failed to copy the schema";
        }
        return false;
    }
    return true;
}

/// A filter a scalar index answers: per fragment it covers, the only rows that may pass. An index that
/// cannot be read is not used: the read scans.
bool choose_candidates(ReadPlanBuild& c) {
    if (c.plan.filter && c.request.use_scalar_index && c.request.index_candidates != nullptr &&
        !c.request.include_deleted_rows && !c.manifest.indices.empty()) {
        std::string why;
        if (!c.request.index_candidates(c.dataset_path, c.manifest, *c.plan.filter, c.candidates, why)) {
            c.candidates.rows.clear();
        }
    }
    return true;
}

/// The fragments the read covers: those asked for, in the order asked, else all of them by id.
bool select_fragments(ReadPlanBuild& c) {
    if (c.request.fragment_ids != nullptr) {
        for (const auto id : *c.request.fragment_ids) {
            const auto it = std::find_if(c.manifest.fragments.begin(), c.manifest.fragments.end(),
                                         [&](const pb::DataFragment& f) { return f.id == id; });
            if (it == c.manifest.fragments.end()) {
                c.error = "fragment " + std::to_string(id) + " not found";
                return false;
            }
            c.fragments.push_back(*it);
        }
    } else {
        c.fragments = c.manifest.fragments;
        std::sort(c.fragments.begin(), c.fragments.end(),
                  [](const pb::DataFragment& a, const pb::DataFragment& b) { return a.id < b.id; });
    }
    if (c.request.include_deleted_rows) {
        for (auto& fragment : c.fragments) {
            fragment.deletion_file = pb::DeletionFile{};
        }
    }
    return true;
}

/// Whether the range is applied to the whole read (after the filter or the mask) or to the fragments as
/// they are laid out; and the base paths the files are found under.
bool set_range_mode(ReadPlanBuild& c) {
    const auto& range = c.request.range;
    // A filtered read decodes whole fragments; its range counts the rows that pass the filter.
    // A row-address mask counts like a filter: the range is applied to the rows it lets through, and the
    // planning arithmetic over manifest row counts never sees a masked row.
    c.has_mask = c.request.row_mask != nullptr;
    if ((c.plan.filter || c.has_mask) && !range.is_whole_dataset()) {
        c.plan.has_post_range = true;
        c.plan.post_range = range;
    }
    c.ranged = !c.plan.filter && !c.has_mask && !range.is_whole_dataset();
    return read_base_paths(c.manifest, c.bases, c.error);
}

/// Counts a fragment's rows that are still rows, and advances `cursor` (the absolute row index of the
/// next fragment's first row) past them.
bool count_fragment_rows(ReadPlanBuild& c, const pb::DataFragment& fragment, std::uint64_t& cursor,
                         std::uint64_t& rows) {
    // Deleted rows are not rows any more: a range, a count and a full read all have to agree,
    // and a full read does not return them. So the plan counts in LOGICAL rows throughout and
    // the deletion filter runs before the range is applied.
    if (fragment.deletion_file.present && fragment.deletion_file.num_deleted_rows > fragment.physical_rows) {
        c.error = "fragment claims more deleted rows than it holds";
        return false;
    }
    rows = fragment.physical_rows -
           (fragment.deletion_file.present ? fragment.deletion_file.num_deleted_rows : 0U);
    if (rows > std::numeric_limits<std::uint64_t>::max() - cursor) {
        c.error = "dataset row count overflows a 64-bit integer";
        return false;
    }
    cursor += rows;
    return true;
}

/// The fragment's files, row ids, deletions and overlays, as the plan records them.
bool describe_fragment(ReadPlanBuild& c, const pb::DataFragment& fragment, std::uint64_t rows, PlannedFile& planned) {
    planned.fragment_id = fragment.id;
    if (!fragment_data_dirs(c.dataset_path, c.bases, fragment, planned.data_dir, planned.file_dirs, c.error)) {
        return false;
    }
    if (c.stable_row_ids && c.plan.ids.row_id) {
        RowIdSequence sequence;
        if (!fragment_row_ids(fragment, sequence, c.error)) {
            return false;
        }
        planned.row_ids = std::make_shared<const RowIdSequence>(std::move(sequence));
    }
    planned.deletion_file = fragment.deletion_file;
    if (!deletion_file_dir(c.dataset_path, c.bases, fragment.deletion_file, planned.deletions_dir, c.error)) {
        return false;
    }
    if (fragment_has_overlays(fragment)) {
        auto overlays = std::make_shared<std::vector<DataOverlay>>();
        if (!read_fragment_overlays(fragment, *overlays, c.error)) {
            return false;
        }
        planned.overlays = std::move(overlays);
    }
    planned.physical_rows = fragment.physical_rows;
    planned.rows = rows;
    return true;
}

/// With a row-address mask, the rows of the fragment it lets through, per row. False when it lets none
/// through, so the fragment is not planned.
bool mask_keeps_fragment(ReadPlanBuild& c, const pb::DataFragment& fragment,
                         std::shared_ptr<const std::vector<std::uint8_t>>& mask_keep) {
    if (!c.has_mask) {
        return true;
    }
    auto allowed = std::make_shared<std::vector<std::uint8_t>>(static_cast<std::size_t>(fragment.physical_rows));
    std::uint64_t kept = 0;
    for (std::uint64_t r = 0; r < fragment.physical_rows; ++r) {
        (*allowed)[static_cast<std::size_t>(r)] = c.request.row_mask->allows((fragment.id << 32U) | r) ? 1U : 0U;
        kept += (*allowed)[static_cast<std::size_t>(r)];
    }
    if (kept == 0U) {
        return false;  // the mask lets none of its rows through
    }
    mask_keep = std::move(allowed);
    return true;
}

/// A read that is not ranged plans the fragment whole, with only the rows an index chose for it when
/// those are few. False when the index says none of its rows can pass.
bool plan_whole_fragment(ReadPlanBuild& c, pb::DataFragment& fragment, PlannedFile& planned,
                         std::shared_ptr<const std::vector<std::uint8_t>> mask_keep) {
    const auto answered = c.candidates.rows.find(fragment.id);
    if (answered != c.candidates.rows.end()) {
        work_stats::add(work_stats::counters().indexed_fragments, 1U);
        if (answered->second.empty()) {
            return false;  // no row of it can pass
        }
        // Too many rows to pick out one by one: reading the fragment through is faster. (A mask is
        // applied to whole fragments, so candidates are not used with one.)
        if (answered->second.size() * 8U < fragment.physical_rows && !c.has_mask) {
            planned.candidates = std::make_shared<const std::vector<std::uint32_t>>(std::move(answered->second));
        }
    }
    planned.files = std::move(fragment.files);
    planned.mask_keep = std::move(mask_keep);
    planned.skip = 0U;
    planned.take = planned.rows;
    return true;
}

/// A ranged read keeps the part of the fragment that the range covers. False when the range misses it:
/// the file is dropped from the plan entirely and never opened.
bool plan_range_slice(ReadPlanBuild& c, pb::DataFragment& fragment, PlannedFile& planned, std::uint64_t first_row,
                      std::uint64_t rows) {
    // Half-open intersection of [first_row, first_row + rows) with the requested range.
    const auto& range = c.request.range;
    const auto want_begin = range.offset;
    const auto want_end = range.length == LanceRowRange::kAllRows
                              ? std::numeric_limits<std::uint64_t>::max()
                              : (range.offset > std::numeric_limits<std::uint64_t>::max() - range.length
                                     ? std::numeric_limits<std::uint64_t>::max()
                                     : range.offset + range.length);
    const auto file_end = first_row + rows;
    const auto begin = std::max(want_begin, first_row);
    const auto end = std::min(want_end, file_end);
    if (begin >= end) {
        return false;
    }
    planned.files = std::move(fragment.files);
    planned.skip = begin - first_row;
    planned.take = end - begin;
    return true;
}

/// Plans every fragment that has files, in order, and checks a range does not start past the last row.
bool plan_fragments(ReadPlanBuild& c) {
    std::uint64_t cursor = 0;  // absolute row index of the next fragment's first row
    for (auto& fragment : c.fragments) {
        if (fragment.files.empty()) {
            continue;
        }
        const auto first_row = cursor;
        std::uint64_t rows = 0;
        if (!count_fragment_rows(c, fragment, cursor, rows)) {
            return false;
        }
        PlannedFile planned;
        if (!describe_fragment(c, fragment, rows, planned)) {
            return false;
        }
        std::shared_ptr<const std::vector<std::uint8_t>> mask_keep;
        if (!mask_keeps_fragment(c, fragment, mask_keep)) {
            continue;
        }
        const bool keep = c.ranged ? plan_range_slice(c, fragment, planned, first_row, rows)
                                   : plan_whole_fragment(c, fragment, planned, std::move(mask_keep));
        if (keep) {
            c.plan.files.push_back(std::move(planned));
        }
    }
    if (c.ranged && c.request.range.offset > cursor) {
        c.error = "row range starts past the end of the dataset (" + std::to_string(cursor) + " rows)";
        return false;
    }
    return true;
}

bool open_read_plan_from_manifest(const std::filesystem::path& dataset_path, pb::Manifest& manifest,
                                  const LanceScanRequest& request, ReadPlan& plan, ArrowSchema& out_schema,
                                  std::string& error) {
    ReadPlanBuild c(dataset_path, manifest, request, plan, out_schema, error);
    const bool ok = start_read_plan(c) && select_output_columns(c) && select_filter_columns(c) &&
                    project_mappings(c) && bind_filter(c) && build_output_schema(c) && choose_candidates(c) &&
                    select_fragments(c) && set_range_mode(c) && plan_fragments(c);
    if (!ok) {
        release_schema_if_held(out_schema);
    }
    return ok;
}

/// Decode every data file up front. The eager reads' second half. Fragments are decoded side by
/// side when there are threads to spare (each may itself split into morsels); the batches come back
/// in fragment order either way.
bool read_all_batches(const ReadPlan& plan, ArrowSchema& out_schema, std::vector<ArrowArray>& out_batches,
                      std::string& error) {
    std::vector<std::vector<ArrowArray>> per_file(plan.files.size());
    std::vector<std::string> errors(plan.files.size());
    parallel::for_each(plan.files.size(), [&](std::size_t f) {
        read_data_file_batches(plan.dataset_path, plan.files[f], plan.mapping, plan.batch_schema(out_schema),
                               per_file[f], errors[f], plan.allowed(), plan.ids, plan.filter_spec());
    });
    for (std::size_t f = 0; f < per_file.size(); ++f) {
        if (!errors[f].empty() && error.empty()) {
            error = errors[f];
        }
    }
    for (auto& batches : per_file) {
        for (auto& batch : batches) {
            out_batches.push_back(batch);
        }
    }
    if (!error.empty()) {
        release_partial_read(out_schema, out_batches);
        return false;
    }
    if (plan.has_post_range) {
        const auto& r = plan.post_range;
        slice_batches(out_batches, r.offset,
                      r.length == LanceRowRange::kAllRows ? -1 : static_cast<std::int64_t>(r.length));
    }
    return true;
}

bool read_dataset_eager(const std::filesystem::path& dataset_path, const LanceScanRequest& request,
                        ArrowSchema& out_schema, std::vector<ArrowArray>& out_batches,
                        std::string& error, bool trusted_input) {
    error.clear();
    out_batches.clear();
    ArrowSchemaInit(&out_schema);

    std::optional<ScopedReadLimits> trusted_scope;
    if (trusted_input) {
        trusted_scope.emplace(trusted_read_limits());
    }
    ReadPlan plan;
    if (!open_read_plan(dataset_path, request, plan, out_schema, error)) {
        return false;
    }
    return read_all_batches(plan, out_schema, out_batches, error);
}

bool read_dataset_eager(const std::filesystem::path& dataset_path,
                        const std::vector<std::string>* column_names, const LanceRowRange& range,
                        ArrowSchema& out_schema, std::vector<ArrowArray>& out_batches,
                        std::string& error, bool trusted_input) {
    LanceScanRequest request;
    request.columns = column_names;
    request.range = range;
    return read_dataset_eager(dataset_path, request, out_schema, out_batches, error, trusted_input);
}

/// Take rows given as physical offsets per fragment (`by_fragment`, ascending), one batch per fragment.
bool take_physical(const ReadPlan& plan, ArrowSchema& out_schema,
                   const std::vector<std::pair<const PlannedFile*, std::vector<std::uint64_t>>>& by_fragment,
                   std::vector<ArrowArray>& out_batches, std::string& error);

}  // namespace

bool lance_dataset_scan_core(const std::filesystem::path& dataset_path, const LanceScanRequest& request,
                             ArrowSchema& out_schema, std::vector<ArrowArray>& out_batches, std::string& error,
                             bool trusted_input) {
    return read_dataset_eager(dataset_path, request, out_schema, out_batches, error, trusted_input);
}

namespace {

/// A standalone data file, as a one-fragment dataset: its own schema (the file's descriptor) with its
/// leaf fields numbered as the file's columns, and the file's directory as the data directory.
/// A blob v2 struct as a data file stores it: its parent carries `lance-encoding:blob` and the five descriptor
/// children (kind, position, size, blob_id, blob_uri) follow it with no ids of their own. Gives each child an id
/// under the parent and the blob v2 extension to the parent, as the dataset's manifest has them, so the file's
/// fields map like a dataset's.
bool is_file_blob_v2_parent(const pb::Field& f) {
    if (f.parent_id >= 0 || f.logical_type != "struct") {
        return false;
    }
    const auto it = f.metadata.find("lance-encoding:blob");
    static const std::vector<std::uint8_t> kTrue{'t', 'r', 'u', 'e'};
    return it != f.metadata.end() && it->second == kTrue;
}

void link_file_blob_v2_children(pb::FileDescriptor& descriptor) {
    std::int32_t next_id = 0;
    for (const auto& f : descriptor.fields) {
        next_id = std::max(next_id, f.id + 1);
    }
    for (std::size_t i = 0; i < descriptor.fields.size(); ++i) {
        auto& parent = descriptor.fields[i];
        if (!is_file_blob_v2_parent(parent)) {
            continue;
        }
        const std::string extension = "lance.blob.v2";
        parent.metadata["ARROW:extension:name"] = std::vector<std::uint8_t>(extension.begin(), extension.end());
        for (std::size_t j = i + 1; j < descriptor.fields.size() && descriptor.fields[j].id == -1 &&
                                    descriptor.fields[j].parent_id == -1;
             ++j) {
            descriptor.fields[j].id = next_id++;
            descriptor.fields[j].parent_id = parent.id;
        }
    }
}

bool open_file_plan(const std::filesystem::path& file_path, const LanceScanRequest& request, ReadPlan& plan,
                    ArrowSchema& out_schema, std::string& error, LanceFileInfo* info = nullptr) {
    pb::FileDescriptor descriptor;
    LanceDataFileFooterLayout layout{};
    if (!read_lance_data_file_footer_and_descriptor(file_path, descriptor, layout, error)) {
        release_schema_if_held(out_schema);
        return false;
    }
    link_file_blob_v2_children(descriptor);
    pb::Manifest manifest;
    manifest.fields = descriptor.fields;
    pb::DataFile file;
    file.path = utf8::string_of(file_path.filename());
    std::unordered_set<std::int32_t> parents;
    for (const auto& f : descriptor.fields) {
        if (f.parent_id >= 0) {
            parents.insert(f.parent_id);
        }
    }
    std::int32_t column = 0;
    if (layout.is_v2_0()) {
        // Format 2.0: every field is a column, in schema order -- structs and lists too -- and a
        // string an older writer stored as list<uint8> is two (its offsets, then its bytes). A
        // packed struct's fields are not: they are read out of the struct's column.
        std::vector<pb::ColumnMetadata> metas;
        if (!read_lance_data_file_column_metadatas(file_path, layout, metas, error)) {
            release_schema_if_held(out_schema);
            return false;
        }
        std::unordered_set<std::int32_t> packed;
        for (const auto& f : descriptor.fields) {
            if (packed.count(f.parent_id) != 0U) {
                packed.insert(f.id);
                continue;
            }
            if (parents.count(f.id) != 0U && static_cast<std::size_t>(column) < metas.size() &&
                v20::column_is_packed_struct(metas[static_cast<std::size_t>(column)])) {
                packed.insert(f.id);
            }
            file.fields.push_back(f.id);
            file.column_indices.push_back(column);
            const bool bytes_as_list = lance_field_is_variable_width(f.logical_type) &&
                                       static_cast<std::size_t>(column) < metas.size() &&
                                       v20::column_is_list_encoded(metas[static_cast<std::size_t>(column)]);
            column += bytes_as_list ? 2 : 1;
        }
    } else {
        // Format 2.1+: a struct is no column of its own, except a packed one (one column for all its children,
        // read out of it). A packed struct's children are not columns.
        std::vector<pb::ColumnMetadata> metas;
        if (!read_lance_data_file_column_metadatas(file_path, layout, metas, error)) {
            release_schema_if_held(out_schema);
            return false;
        }
        std::unordered_set<std::int32_t> packed;
        for (const auto& f : descriptor.fields) {
            if (packed.count(f.parent_id) != 0U) {
                packed.insert(f.id);
                continue;
            }
            if (is_file_blob_v2_parent(f)) {
                // A blob v2 struct is one column: its descriptor's pages, from which its children are read.
                packed.insert(f.id);
                file.fields.push_back(f.id);
                file.column_indices.push_back(column++);
                continue;
            }
            const bool is_parent = parents.count(f.id) != 0U;
            if (is_parent && !(static_cast<std::size_t>(column) < metas.size() &&
                               column_is_packed_struct_v21(DataFileIo(file_path), metas[static_cast<std::size_t>(column)],
                                                           f.logical_type, descriptor_child_widths(descriptor, f.id)))) {
                continue;
            }
            if (is_parent) {
                packed.insert(f.id);
            }
            file.fields.push_back(f.id);
            file.column_indices.push_back(column++);
        }
    }
    if (static_cast<std::uint32_t>(column) != layout.num_columns) {
        release_schema_if_held(out_schema);
        error = "the file has " + std::to_string(layout.num_columns) + " columns for " + std::to_string(column) +
                " leaf fields; nanolance reads files whose every leaf field is one column";
        return false;
    }
    pb::DataFragment fragment;
    fragment.physical_rows = descriptor.length;
    fragment.files.push_back(file);
    manifest.fragments.push_back(fragment);
    if (info != nullptr) {
        info->num_rows = descriptor.length;
        info->num_columns = layout.num_columns;
        std::vector<pb::ColumnMetadata> columns;
        if (!read_lance_data_file_column_metadatas(file_path, layout, columns, error)) {
            release_schema_if_held(out_schema);
            return false;
        }
        info->pages.clear();
        for (const auto& c : columns) {
            auto& pages = info->pages.emplace_back();
            for (const auto& p : c.pages) {
                LanceFileInfo::Page page;
                page.rows = p.length;
                page.priority = p.priority;
                page_layout::PageLayout layout_of_page;
                std::string ignored;
                page.encoding = page_layout::decode_page_layout(p.encoding, layout_of_page, ignored)
                                    ? page_layout::describe(layout_of_page)
                                    : std::string("unknown");
                for (std::size_t b = 0; b < p.buffer_offsets.size() && b < p.buffer_sizes.size(); ++b) {
                    page.buffers.emplace_back(p.buffer_offsets[b], p.buffer_sizes[b]);
                }
                pages.push_back(std::move(page));
            }
        }
    }
    if (!open_read_plan_from_manifest(file_path.parent_path(), manifest, request, plan, out_schema, error)) {
        return false;
    }
    // A bare file name ("x.lance") has an empty parent, and an empty data_dir means <dataset>/data:
    // name the current directory instead.
    const auto dir = file_path.parent_path().empty() ? std::filesystem::path(".") : file_path.parent_path();
    for (auto& planned : plan.files) {
        planned.data_dir = dir;
    }
    return true;
}

}  // namespace

bool lance_file_read(const std::filesystem::path& file_path, const LanceScanRequest& request,
                     ArrowSchema& out_schema, std::vector<ArrowArray>& out_batches, std::string& error) {
    error.clear();
    out_batches.clear();
    ArrowSchemaInit(&out_schema);
    ReadPlan plan;
    if (!open_file_plan(file_path, request, plan, out_schema, error)) {
        return false;
    }
    return read_all_batches(plan, out_schema, out_batches, error);
}

bool lance_file_take(const std::filesystem::path& file_path, const LanceScanRequest& request,
                     const std::vector<std::uint64_t>& rows, ArrowSchema& out_schema,
                     std::vector<ArrowArray>& out_batches, std::string& error) {
    const DataFileReadScope read_scope;  // one validation of each file for the whole take
    error.clear();
    out_batches.clear();
    ArrowSchemaInit(&out_schema);
    ReadPlan plan;
    LanceScanRequest whole = request;
    whole.range = LanceRowRange{};
    if (!open_file_plan(file_path, whole, plan, out_schema, error)) {
        return false;
    }
    std::vector<std::uint64_t> wanted(rows);
    std::sort(wanted.begin(), wanted.end());
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    if (plan.files.empty()) {
        if (!wanted.empty()) {
            release_schema_if_held(out_schema);
            error = "row " + std::to_string(wanted.front()) + " is past the end of the file (0 rows)";
            return false;
        }
        return true;
    }
    if (!wanted.empty() && wanted.back() >= plan.files.front().physical_rows) {
        release_schema_if_held(out_schema);
        error = "row " + std::to_string(wanted.back()) + " is past the end of the file (" +
                std::to_string(plan.files.front().physical_rows) + " rows)";
        return false;
    }
    std::vector<std::pair<const PlannedFile*, std::vector<std::uint64_t>>> by_fragment;
    if (!wanted.empty()) {
        by_fragment.emplace_back(&plan.files.front(), wanted);
    }
    return take_physical(plan, out_schema, by_fragment, out_batches, error);
}

bool lance_file_info(const std::filesystem::path& file_path, LanceFileInfo& info, ArrowSchema& out_schema,
                     std::string& error) {
    error.clear();
    ArrowSchemaInit(&out_schema);
    ReadPlan plan;
    if (!open_file_plan(file_path, LanceScanRequest{}, plan, out_schema, error, &info)) {
        return false;
    }
    pb::FileDescriptor descriptor;
    LanceDataFileFooterLayout layout{};
    if (!read_lance_data_file_footer_and_descriptor(file_path, descriptor, layout, error)) {
        if (out_schema.release != nullptr) {
            out_schema.release(&out_schema);
        }
        return false;
    }
    for (const auto& [key, value] : descriptor.schema_metadata) {
        info.schema_metadata[key] = std::string(value.begin(), value.end());
    }
    return true;
}

namespace {

bool take_physical(const ReadPlan& plan, ArrowSchema& out_schema,
                   const std::vector<std::pair<const PlannedFile*, std::vector<std::uint64_t>>>& by_fragment,
                   std::vector<ArrowArray>& out_batches, std::string& error) {
    for (const auto& [planned, physical] : by_fragment) {
        ArrowArray batch{};
        if (!plan.mapping.fields.empty() &&
            !take_from_data_file(plan.dataset_path, *planned, plan.mapping, plan.batch_schema(out_schema), physical,
                                 batch, error, plan.allowed())) {
            release_partial_read(out_schema, out_batches);
            return false;
        }
        if (plan.ids.any() && !add_row_id_columns(batch, static_cast<std::int64_t>(physical.size()),
                                                  planned->fragment_id, physical, plan.ids,
                                                  planned->row_ids.get(), error)) {
            release_partial_read(out_schema, out_batches);
            return false;
        }
        out_batches.push_back(batch);
    }
    return true;
}

bool open_take(const std::filesystem::path& dataset_path, const LanceScanRequest& request, ReadPlan& plan,
               ArrowSchema& out_schema, std::string& error,
               std::optional<ScopedReadLimits>& trusted_scope, bool trusted_input) {
    error.clear();
    ArrowSchemaInit(&out_schema);
    if (trusted_input) {
        trusted_scope.emplace(trusted_read_limits());
    }
    LanceScanRequest whole = request;
    whole.range = LanceRowRange{};
    return open_read_plan(dataset_path, whole, plan, out_schema, error);
}

}  // namespace

bool lance_dataset_take(const std::filesystem::path& dataset_path, const LanceScanRequest& request,
                        const std::vector<std::uint64_t>& indices, ArrowSchema& out_schema,
                        std::vector<ArrowArray>& out_batches, std::string& error, bool trusted_input) {
    const DataFileReadScope read_scope;  // one validation of each file for the whole take
    out_batches.clear();
    std::optional<ScopedReadLimits> trusted_scope;
    ReadPlan plan;
    if (!open_take(dataset_path, request, plan, out_schema, error, trusted_scope, trusted_input)) {
        return false;
    }
    std::vector<std::uint64_t> wanted(indices);
    std::sort(wanted.begin(), wanted.end());
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    std::uint64_t total = 0;
    for (const auto& planned : plan.files) {
        total += planned.rows;
    }
    if (!wanted.empty() && wanted.back() >= total) {
        release_schema_if_held(out_schema);
        error = "row " + std::to_string(wanted.back()) + " is past the end of the dataset (" + std::to_string(total) +
                " rows)";
        return false;
    }
    std::vector<std::pair<const PlannedFile*, std::vector<std::uint64_t>>> by_fragment;
    std::uint64_t cursor = 0;
    std::size_t w = 0;
    for (const auto& planned : plan.files) {
        const auto first = cursor;
        cursor += planned.rows;
        std::vector<std::uint64_t> logical;
        while (w < wanted.size() && wanted[w] < cursor) {
            logical.push_back(wanted[w++] - first);
        }
        if (logical.empty()) {
            continue;
        }
        std::vector<std::uint64_t> physical;
        if (!physical_rows_of(planned, logical, physical, error)) {
            release_schema_if_held(out_schema);
            return false;
        }
        by_fragment.emplace_back(&planned, std::move(physical));
    }
    return take_physical(plan, out_schema, by_fragment, out_batches, error);
}

bool lance_dataset_take_rows(const std::filesystem::path& dataset_path, const LanceScanRequest& request,
                             const std::vector<std::uint64_t>& addresses, ArrowSchema& out_schema,
                             std::vector<ArrowArray>& out_batches, std::string& error, bool trusted_input) {
    const DataFileReadScope read_scope;  // one validation of each file for the whole take
    out_batches.clear();
    std::optional<ScopedReadLimits> trusted_scope;
    ReadPlan plan;
    if (!open_take(dataset_path, request, plan, out_schema, error, trusted_scope, trusted_input)) {
        return false;
    }
    std::vector<std::uint64_t> wanted(addresses);
    std::sort(wanted.begin(), wanted.end());
    wanted.erase(std::unique(wanted.begin(), wanted.end()), wanted.end());
    std::map<std::uint64_t, const PlannedFile*> fragments;
    for (const auto& planned : plan.files) {
        fragments.emplace(planned.fragment_id, &planned);
    }
    std::vector<std::pair<const PlannedFile*, std::vector<std::uint64_t>>> by_fragment;
    for (const auto address : wanted) {
        const auto fragment_id = address >> 32U;
        const auto offset = address & 0xFFFFFFFFULL;
        const auto it = fragments.find(fragment_id);
        if (it == fragments.end() || offset >= it->second->physical_rows) {
            release_schema_if_held(out_schema);
            error = "row address " + std::to_string(address) + " (fragment " + std::to_string(fragment_id) +
                    ", row " + std::to_string(offset) + ") is not in the dataset";
            return false;
        }
        if (by_fragment.empty() || by_fragment.back().first != it->second) {
            by_fragment.emplace_back(it->second, std::vector<std::uint64_t>{});
        }
        by_fragment.back().second.push_back(offset);
    }
    return take_physical(plan, out_schema, by_fragment, out_batches, error);
}

bool lance_table_take(const std::filesystem::path& dataset_path, const std::vector<std::string>* column_names,
                      const std::vector<std::uint64_t>& indices, ArrowSchema& out_schema,
                      std::vector<ArrowArray>& out_batches, std::string& error, bool trusted_input) {
    LanceScanRequest request;
    request.columns = column_names;
    return lance_dataset_take(dataset_path, request, indices, out_schema, out_batches, error, trusted_input);
}

bool lance_table_read_dataset(const std::filesystem::path& dataset_path, ArrowSchema& out_schema,
                              std::vector<ArrowArray>& out_batches, std::string& error,
                              bool trusted_input) {
    return read_dataset_eager(dataset_path, /*column_names=*/nullptr, LanceRowRange{}, out_schema,
                              out_batches, error, trusted_input);
}

bool lance_table_read_dataset_projected(const std::filesystem::path& dataset_path,
                                        const std::vector<std::string>& column_names,
                                        ArrowSchema& out_schema, std::vector<ArrowArray>& out_batches,
                                        std::string& error, bool trusted_input) {
    return read_dataset_eager(dataset_path, &column_names, LanceRowRange{}, out_schema, out_batches,
                              error, trusted_input);
}

bool lance_table_read_dataset_range(const std::filesystem::path& dataset_path,
                                    const std::vector<std::string>* column_names,
                                    const LanceRowRange& range, ArrowSchema& out_schema,
                                    std::vector<ArrowArray>& out_batches, std::string& error,
                                    bool trusted_input) {
    return read_dataset_eager(dataset_path, column_names, range, out_schema, out_batches, error,
                              trusted_input);
}

/// The stream's state. Held by pointer so the public header stays free of the manifest and schema
/// mapping types.
struct LanceTableStream::Impl {
    ReadPlan plan;
    ArrowSchema schema{};   // the stream's own copy; the caller got a deep copy at open()
    std::size_t cursor = 0;
    bool trusted_input = false;
    std::deque<ArrowArray> pending;  // the current fragment's batches not yet handed out
    // A filtered read's row range, counted over the rows that pass: rows still to skip, and to return.
    std::uint64_t skip = 0;
    std::uint64_t remaining = LanceRowRange::kAllRows;

    ~Impl() {
        for (auto& batch : pending) {
            if (batch.release != nullptr) {
                ArrowArrayRelease(&batch);
            }
        }
        release_schema_if_held(schema);
    }
};

LanceTableStream::LanceTableStream() = default;
LanceTableStream::~LanceTableStream() = default;
LanceTableStream::LanceTableStream(LanceTableStream&&) noexcept = default;
LanceTableStream& LanceTableStream::operator=(LanceTableStream&&) noexcept = default;

bool LanceTableStream::open(const std::filesystem::path& dataset_path,
                            const std::vector<std::string>* column_names, ArrowSchema& out_schema,
                            LanceTableStream& out, std::string& error, bool trusted_input) {
    return open_range(dataset_path, column_names, LanceRowRange{}, out_schema, out, error, trusted_input);
}

bool LanceTableStream::open_range(const std::filesystem::path& dataset_path,
                                  const std::vector<std::string>* column_names,
                                  const LanceRowRange& range, ArrowSchema& out_schema,
                                  LanceTableStream& out, std::string& error, bool trusted_input) {
    LanceScanRequest request;
    request.columns = column_names;
    request.range = range;
    return open_request_core(dataset_path, request, out_schema, out, error, trusted_input);
}

bool LanceTableStream::open_request_core(const std::filesystem::path& dataset_path,
                                         const LanceScanRequest& request, ArrowSchema& out_schema,
                                         LanceTableStream& out, std::string& error, bool trusted_input) {
    error.clear();
    ArrowSchemaInit(&out_schema);

    std::optional<ScopedReadLimits> trusted_scope;
    if (trusted_input) {
        trusted_scope.emplace(trusted_read_limits());
    }

    auto impl = std::make_unique<Impl>();
    impl->trusted_input = trusted_input;
    if (!open_read_plan(dataset_path, request, impl->plan, out_schema, error)) {
        return false;
    }
    // The stream keeps its own schema: read_data_file_batch builds each batch against one, and the
    // caller owns (and may release) the schema it was handed the moment open() returns.
    if (ArrowSchemaDeepCopy(&impl->plan.batch_schema(out_schema), &impl->schema) != NANOARROW_OK) {
        release_schema_if_held(out_schema);
        error = "failed to copy the dataset schema for the stream";
        return false;
    }
    if (impl->plan.has_post_range) {
        impl->skip = impl->plan.post_range.offset;
        impl->remaining = impl->plan.post_range.length;
    }
    out.impl_ = std::move(impl);
    return true;
}

bool LanceTableStream::next(ArrowArray& out_batch, std::string& error) {
    error.clear();
    out_batch = ArrowArray{};
    if (impl_ == nullptr) {
        error = "stream is not open";
        return false;
    }
    // A fragment may come back as several batches (one per morsel of a parallel read).
    while (impl_->pending.empty()) {
        if (impl_->cursor >= impl_->plan.files.size()) {
            return true;  // end of stream: out_batch.release stays null
        }
        // The limits are per-thread and scoped, so a trusted stream has to re-establish them on every
        // next() -- open()'s scope ended when open() returned.
        std::optional<ScopedReadLimits> trusted_scope;
        if (impl_->trusted_input) {
            trusted_scope.emplace(trusted_read_limits());
        }
        const auto& planned = impl_->plan.files[impl_->cursor];
        std::vector<ArrowArray> batches;
        if (!read_data_file_batches(impl_->plan.dataset_path, planned, impl_->plan.mapping, impl_->schema, batches,
                                    error, impl_->plan.allowed(), impl_->plan.ids, impl_->plan.filter_spec())) {
            out_batch = ArrowArray{};
            return false;
        }
        ++impl_->cursor;
        impl_->pending.insert(impl_->pending.end(), batches.begin(), batches.end());
    }
    out_batch = impl_->pending.front();
    impl_->pending.pop_front();
    if (impl_->plan.has_post_range) {
        // Skip and cut to the range, then stop reading once it is complete.
        auto rows = static_cast<std::uint64_t>(out_batch.length);
        if (impl_->remaining == 0U || impl_->skip >= rows) {
            impl_->skip -= std::min(impl_->skip, rows);
            ArrowArrayRelease(&out_batch);
            out_batch = ArrowArray{};
            if (impl_->remaining == 0U) {
                for (auto& b : impl_->pending) {
                    ArrowArrayRelease(&b);
                }
                impl_->pending.clear();
                impl_->cursor = impl_->plan.files.size();
                return true;
            }
            return next(out_batch, error);
        }
        const auto first = impl_->skip;
        const auto count = std::min(rows - first, impl_->remaining);
        impl_->skip = 0;
        if (impl_->remaining != LanceRowRange::kAllRows) {
            impl_->remaining -= count;
        }
        if (first != 0U || count != rows) {
            auto shared = std::make_shared<SharedBatch>(std::move(out_batch));
            out_batch = slice_batch(shared, static_cast<std::int64_t>(first), static_cast<std::int64_t>(count));
        }
    }
    return true;
}


bool lance_table_read_schema(const std::filesystem::path& dataset_path, ArrowSchema& out_schema,
                             std::string& error) {
    return lance_dataset_schema(dataset_path, LanceScanRequest{}, out_schema, error);
}

bool lance_dataset_schema(const std::filesystem::path& dataset_path, const LanceScanRequest& request,
                          ArrowSchema& out_schema, std::string& error) {
    error.clear();
    ArrowSchemaInit(&out_schema);

    pb::Manifest manifest{};
    if (!load_request_manifest(dataset_path, request, manifest, error)) {
        release_schema_if_held(out_schema);
        return false;
    }
    LanceSchemaMapping mapping;
    if (!lance_schema_mapping_from_manifest(manifest, mapping, error)) {
        release_schema_if_held(out_schema);
        return false;
    }
    if (!build_schema_from_mapping(mapping, out_schema, error)) {
        release_schema_if_held(out_schema);
        return false;
    }
    if (!set_dataset_schema_metadata(out_schema, manifest, error)) {
        release_schema_if_held(out_schema);
        return false;
    }
    return true;
}

bool lance_fields_arrow_schema(const std::vector<pb::Field>& fields,
                               const std::map<std::string, std::vector<std::uint8_t>>& schema_metadata,
                               ArrowSchema& out_schema, std::string& error) {
    error.clear();
    ArrowSchemaInit(&out_schema);
    pb::Manifest manifest{};
    manifest.fields = fields;
    manifest.schema_metadata = schema_metadata;
    LanceSchemaMapping mapping;
    if (!lance_schema_mapping_from_manifest(manifest, mapping, error) ||
        !build_schema_from_mapping(mapping, out_schema, error) ||
        !set_dataset_schema_metadata(out_schema, manifest, error)) {
        release_schema_if_held(out_schema);
        return false;
    }
    return true;
}

bool lance_table_count_rows(const std::filesystem::path& dataset_path, std::uint64_t& out_rows,
                            std::string& error) {
    error.clear();
    out_rows = 0;

    pb::Manifest manifest{};
    std::uint64_t version = 0;
    if (!load_latest_manifest(dataset_path, manifest, version, error)) {
        return false;
    }
    // Summed from the fragments rather than taken from a total field: the count has to agree with
    // what a read actually returns, and a read walks these same fragments. That is also why deleted
    // rows are subtracted -- a read does not return them, so counting them would make count_rows
    // disagree with len(read_table(...)), which is the one thing it must never do.
    for (const auto& fragment : manifest.fragments) {
        const auto deleted =
            fragment.deletion_file.present ? fragment.deletion_file.num_deleted_rows : 0U;
        if (deleted > fragment.physical_rows) {
            error = "fragment claims more deleted rows than it holds";
            out_rows = 0;
            return false;
        }
        const auto live = fragment.physical_rows - deleted;
        if (live > UINT64_MAX - out_rows) {
            error = "dataset row count overflows a 64-bit integer";
            out_rows = 0;
            return false;
        }
        out_rows += live;
    }
    return true;
}

}  // namespace nano_lance
