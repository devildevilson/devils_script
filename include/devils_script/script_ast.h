#pragma once

#include <vector>
#include <string>
#include <string_view>
#include <tuple>

#include "tavl/tavl.h"
#include "tavl/ext.h"

// AST adapter between TAVL and the devils_script semantic compiler.
//
// TAVL owns tokenization, comments, escaping and brackets, and supplies the operator table.
// The AST builder applies precedence in a Pratt pass. It produces a flat prefix tree with
// a synthetic object root whose children are the input rows. Each node stores the footprint
// of its descendants. Normalization splits scope paths. The semantic compiler picks the
// implicit root combinator from the result type, resolves types and emits commands.
//
// `=` and `?=` are right-associative call operators with the lowest precedence. Storage uses
// builtins such as ctx_save and ctx_set. Braces always produce an object node, even around
// one child. Juxtaposed calls f(...) and f{...} have an empty operator token. Infix calls and
// math pairs keep their operator token.
//
// The streaming parser keeps incomplete rows so it can resume with more input. It reports
// the first critical TAVL error or the AST error for the row, with text in error_message.

namespace devils_script {

// State retained across chunks of a streamed row.
struct script_ast_context {
  std::vector<tavl::event> events;
  tavl::error error;           // first critical tavl error of the current row, kept across resumes
  std::string error_message;   // full text of the error make_script_ast last returned
  size_t nest_counter = 0;
  bool got_start = false;

  void clear();
};

// Parse one row with a parser configured by system::configure_parser.
// Return row_end, eof or not_enought_data, retaining state when more input is needed.
std::tuple<tavl::event, tavl::error> make_script_ast(tavl::parser& p, script_ast_context& ctx, std::vector<tavl::node>& ast_nodes);

// Parse a whole string and throw on the first syntax error.
std::vector<tavl::node> make_script_ast(tavl::parser& p, std::string_view src);

}
