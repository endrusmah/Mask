#pragma once

// JSON mapping of graph nodes, links and bank settings (schema "mask.graph" v3), shared by the
// file format (graph_store.cpp) and the clipboard fragment (graph_document.cpp).
//
// Node:  {"id","type":<catalog typeKey>,"x","y","name","disabled","collapsed","untrusted",
//         "params":{<param key>: value}}
// Link:  {"id","from":[node,port],"to":[node,port],"flow","delayMs","jitter","condition",
//         "condArg","condText","label","muted"}
//
// Parameter values by catalog ParamType:
//   Bool                         -> true / false
//   Int, Float, Monitor, Layer,
//   NodeRef                      -> number
//   Enum                         -> number (the catalog option *value*, e.g. mouse buttons use
//                                   VK codes 1/2/4/5/6; option values are stable by contract)
//   Key                          -> {"vk": n, "code": "VK_F8"}  (a bare number or code string
//                                   is also accepted on read)
//   Color                        -> "#RRGGBB"                   (a number is accepted on read)
//   Text, Path, Device           -> string
// Unknown parameter keys are ignored; missing keys take catalog defaults; every value is
// clamped by NormalizeParams.
//
// Graph-level enums are written as stable lowercase strings (numbers are accepted on read):
//   flow:          "sequential" | "parallel" | "cancel_previous"
//   condition:     "always" | "layer_is" | "key_held" | "probability"
//   releasePolicy: "finish_run" | "stop_on_release"
//   concurrency:   "ignore" | "restart" | "queue" | "parallel"
//   priority:      "low" | "normal" | "high" | "realtime"

#include "graph/graph_types.hpp"
#include "graph/json_lite.hpp"

namespace mask::graph {

[[nodiscard]] json::Value NodeToJson(const GraphNode& node);
/// False when the value is not an object or the type key is unknown. `out.params` is normalized.
[[nodiscard]] bool NodeFromJson(const json::Value& v, GraphNode& out);

[[nodiscard]] json::Value LinkToJson(const GraphLink& link);
/// False when the value is not an object or the endpoints are missing. Fields are range-checked
/// but endpoints are not validated against nodes (SanitizeGraph does that).
[[nodiscard]] bool LinkFromJson(const json::Value& v, GraphLink& out);

[[nodiscard]] json::Value BankToJson(const BankSettings& bank);
void BankFromJson(const json::Value& v, BankSettings& out);

[[nodiscard]] json::Value ViewToJson(const GraphViewState& view);
void ViewFromJson(const json::Value& v, GraphViewState& out);

/// Clamps a link's numeric/enum fields and text lengths into their valid ranges.
void SanitizeLinkFields(GraphLink& link) noexcept;

} // namespace mask::graph
