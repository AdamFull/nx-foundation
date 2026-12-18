#pragma once

#include "core/foundation/core/config.h"
#include "core/foundation/serialization/json.h"

#include <span>

namespace nx::json {

/// The container version encode_document writes and its reader accepts.
inline constexpr u16 DOCUMENT_VERSION = 1;

/// Parses an authored JSON asset. JSONC line/block comments and trailing
/// commas are accepted for authoring convenience, then object members whose
/// names begin with '_' (or equal "$comment") are removed recursively. Those
/// names are reserved for editor notes and must never enter a cooked payload.
[[nodiscard]] result<value> parse_asset_document(nx::string_view text);

/// Removes the reserved authoring-only members from an already parsed tree.
/// Array elements are retained, but objects nested inside them are cleaned.
void strip_asset_comments(value &root);

/// Parses and rewrites an authored JSON asset as strict JSON, compact by
/// default. Useful for typed cookers and resource bundles whose existing
/// parsers own the runtime schema but whose embedded source must not retain
/// comments. Callers integrating a restricted third-party parser may request
/// formatted output without duplicating the asset-cleaning policy.
[[nodiscard]] result<nx::string>
normalize_asset_document(nx::string_view text,
                         const write_options &options = {});

/// Encodes an arbitrary JSON value tree in the engine's versioned NVA
/// container. This is the common cooked representation for JSON-backed
/// configuration assets whose runtime schema remains owned by their consumer.
[[nodiscard]] nx::vector<u8> encode_document(const value &root);

/// Decodes a document produced by encode_document. False means the bytes are
/// not a supported JSON document container; @p out is left unchanged.
[[nodiscard]] bool decode_document(std::span<const u8> bytes, value &out);

/// The cooked sibling of an authored JSON asset. The source extension remains
/// part of the name so different authored formats cannot collide.
[[nodiscard]] nx::string document_cooked_path(nx::string_view source);

/// Loads the cooked sibling first. Editor/development builds may use authored
/// JSON only when the cooked sibling is absent. Shipping builds require the
/// cooked asset, and a present but unreadable or malformed cook always fails.
NX_DEPRECATED_MSG("blocks the caller on its reads: use nx::json::load_document "
                  "in async_documents.h")
[[nodiscard]] bool load_document_file(nx::string_view source, value &out);

} // namespace nx::json
