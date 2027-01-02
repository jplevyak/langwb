#include "workbench/workbench.h"
#include "ifa_bridge/meta_abi.h"

#include <map>
#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <set>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace langwb {

namespace {

void dump_attrs_tree_local(const syntax::SyntaxObj *node, const ifa_bridge::AnalysisAttrs &attrs,
                           FILE *fp, int indent = 0) {
  if (!node) return;
  const auto *a = attrs.get(node);
  if (a && a->analyzed) {
    for (int i = 0; i < indent; ++i) std::fputc(' ', fp);
    std::fprintf(fp, "%s \"%s\" [id=%llu", node->symbol.c_str(), node->text.c_str(),
                 static_cast<unsigned long long>(node->node_id));
    if (!a->type_names.empty()) {
      std::fprintf(fp, " type=");
      for (size_t i = 0; i < a->type_names.size(); ++i) {
        if (i > 0) std::fputc('|', fp);
        std::fprintf(fp, "%s", a->type_names[i].c_str());
      }
    }
    if (a->has_const_i64) {
      std::fprintf(fp, " const=%lld", static_cast<long long>(a->const_i64));
    } else if (a->has_const_f64) {
      std::fprintf(fp, " const=%s", ifa_bridge::f64_text(a->const_f64).c_str());
    }
    if (!a->field_names.empty()) {
      std::fprintf(fp, " fields={");
      for (size_t i = 0; i < a->field_names.size(); ++i) {
        if (i > 0) std::fputc(',', fp);
        std::fprintf(fp, "%s", a->field_names[i].c_str());
      }
      std::fputc('}', fp);
    }
    if (a->contour_count > 1) {
      std::fprintf(fp, " ctr=%d", a->contour_count);
    }
    std::fprintf(fp, "]\n");
  }
  for (const syntax::SyntaxObj *c : node->children) {
    dump_attrs_tree_local(c, attrs, fp, indent + 2);
  }
}

// Clones a SyntaxObj subtree assigning fresh `node_id`s so a subsequent IFA
// analysis pass maps each clone's nodes independently in AnalysisAttrs.
syntax::SyntaxObj *clone_fresh_ids(const syntax::SyntaxObj *node) {
  if (!node) return nullptr;
  syntax::SyntaxObj *out = node->clone();
  auto assign_ids = [](auto &self, syntax::SyntaxObj *n) -> void {
    if (!n) return;
    n->node_id = syntax::SyntaxObj::next_node_id();
    for (syntax::SyntaxObj *c : n->children) self(self, c);
  };
  assign_ids(assign_ids, out);
  return out;
}

// Canonical alpha-equivalent signature of an expanded SyntaxObj (normalizing
// ScopeIds by order of first appearance) for decision-keyed contour grouping.
void append_syntax_sig(const syntax::SyntaxObj *n,
                       std::unordered_map<syntax::ScopeId, uint32_t> &scope_norm,
                       std::string &out) {
  if (!n) {
    out += "null;";
    return;
  }
  out += n->symbol;
  out.push_back(':');
  if (n->is_terminal) {
    out += n->text;
    out.push_back('{');
    const auto &raw = n->scopes.raw();
    for (size_t i = 0; i < raw.size(); ++i) {
      if (i > 0) out.push_back(',');
      auto [it, ins] = scope_norm.emplace(raw[i], static_cast<uint32_t>(scope_norm.size()));
      out += std::to_string(it->second);
    }
    out.push_back('}');
  } else {
    out.push_back('(');
    for (const syntax::SyntaxObj *c : n->children) {
      append_syntax_sig(c, scope_norm, out);
      out.push_back(',');
    }
    out.push_back(')');
  }
}

std::string syntax_sig(const syntax::SyntaxObj *n) {
  std::string out;
  std::unordered_map<syntax::ScopeId, uint32_t> scope_norm;
  append_syntax_sig(n, scope_norm, out);
  return out;
}

syntax::SyntaxObj *unwrap_lambda_stx(syntax::SyntaxObj *n) {
  while (n) {
    if (n->core.kind == parse::CoreFormKind::Lambda) return n;
    if (n->core.kind == parse::CoreFormKind::Paren && n->core.inner >= 0 &&
        static_cast<size_t>(n->core.inner) < n->children.size()) {
      n = n->children[static_cast<size_t>(n->core.inner)];
      continue;
    }
    if (n->core.kind == parse::CoreFormKind::PassThrough && n->children.size() == 1) {
      n = n->children[0];
      continue;
    }
    break;
  }
  return nullptr;
}

struct CloneTarget {
  std::string name;
  syntax::ScopeSet scopes;  // fresh hygienic ScopeSet containing ONLY the clone's ScopeId
};

// Records, for a split a check asked for, the calls redirected to each copy
// (by the copy's name), so an error inside a copy can name them (Step 14 C3).
template <typename CloneCall>
void note_clone_calls(std::unordered_map<std::string, std::vector<CloneCall>> &out,
                      const syntax::SyntaxObj *root,
                      const std::unordered_map<uint64_t, CloneTarget> &redirects) {
  std::unordered_map<std::string, std::vector<CloneCall>> calls;
  // `in_copy`: the earlier split copy (`def __c_g_0 = …`) the walk is in.
  auto find = [&](auto &self, const syntax::SyntaxObj *n, const std::string &in_copy) -> void {
    if (!n) return;
    if (auto it = redirects.find(n->node_id); it != redirects.end()) {
      calls[it->second.name].push_back(CloneCall{syntax::range_of(n), in_copy});
    }
    std::string inner = in_copy;
    if ((n->core.kind == parse::CoreFormKind::Define || n->core.kind == parse::CoreFormKind::Let ||
         n->core.kind == parse::CoreFormKind::LetRec) &&
        n->core.bind >= 0 && static_cast<size_t>(n->core.bind) < n->children.size()) {
      const syntax::SyntaxObj *b = n->children[static_cast<size_t>(n->core.bind)];
      while (b && !b->is_terminal && b->children.size() == 1) b = b->children[0];
      if (b && out.count(b->text.str())) inner = b->text.str();
    }
    for (const syntax::SyntaxObj *c : n->children) {
      // A `let`'s body is outside the copy its right-hand side is.
      bool in_rhs = n->core.rhs >= 0 && static_cast<size_t>(n->core.rhs) < n->children.size() &&
                    n->children[static_cast<size_t>(n->core.rhs)] == c;
      self(self, c, in_rhs ? inner : in_copy);
    }
  };
  find(find, root, std::string());
  for (auto &[name, list] : calls) out[name] = std::move(list);
}

// Rewrites App nodes whose node_id is in `redirects` to call the specialized clone
// identifier using the clone's fresh ScopeSet (cannot be captured by user bindings).
// A copy of `node` whose children are still `node`'s own (each caller
// replaces them). `clone()` copies the whole subtree, so cloning and then
// rewriting each child copied a node once per level above it: quadratic in
// the depth, with a GC finalizer per copy (Step 16, W3).
syntax::SyntaxObj *copy_node(const syntax::SyntaxObj *node) {
  syntax::SyntaxObj *out = node->clone_shallow();
  out->children.assign(node->children.begin(), node->children.end());
  return out;
}

syntax::SyntaxObj *rewrite_redirected_calls(
    syntax::SyntaxObj *node, const std::unordered_map<uint64_t, CloneTarget> &redirects) {
  if (!node || redirects.empty()) return node;
  if (node->core.kind == parse::CoreFormKind::App && node->core.fn >= 0 &&
      static_cast<size_t>(node->core.fn) < node->children.size()) {
    if (auto it = redirects.find(node->node_id); it != redirects.end()) {
      syntax::SyntaxObj *out = copy_node(node);
      size_t fn_idx = static_cast<size_t>(out->core.fn);
      auto *fn_id = new syntax::SyntaxObj();
      fn_id->node_id = syntax::SyntaxObj::next_node_id();
      fn_id->symbol = "[a-zA-Z_][a-zA-Z0-9_]*";
      fn_id->text = it->second.name;
      fn_id->is_terminal = true;
      fn_id->core.kind = parse::CoreFormKind::Ident;
      fn_id->scopes = it->second.scopes;
      fn_id->line = out->children[fn_idx]->line;
      fn_id->col = out->children[fn_idx]->col;
      fn_id->end_line = out->children[fn_idx]->end_line;
      fn_id->end_col = out->children[fn_idx]->end_col;
      out->children[fn_idx] = fn_id;
      for (size_t i = 0; i < out->children.size(); ++i) {
        if (i == fn_idx) continue;
        out->children[i] = rewrite_redirected_calls(out->children[i], redirects);
      }
      return out;
    }
  }
  syntax::SyntaxObj *out = nullptr;
  for (size_t i = 0; i < node->children.size(); ++i) {
    syntax::SyntaxObj *c = rewrite_redirected_calls(node->children[i], redirects);
    if (c != node->children[i]) {
      if (!out) out = copy_node(node);
      out->children[i] = c;
    }
  }
  return out ? out : node;
}

// Checks whether a record-literal initializer is guaranteed side-effect-free
// (so dropping an unused default binding after hoisting its lambdas cannot
// discard side effects in sibling fields).
bool is_pure_record_init(const syntax::SyntaxObj *node) {
  if (!node) return true;
  using parse::CoreFormKind;
  switch (node->core.kind) {
    case CoreFormKind::Lambda:
    case CoreFormKind::Datum:
    case CoreFormKind::String:
    case CoreFormKind::Ident:
      return true;
    case CoreFormKind::PassThrough:
    case CoreFormKind::Paren:
    case CoreFormKind::Record:
    case CoreFormKind::None:
      for (const syntax::SyntaxObj *c : node->children) {
        if (!is_pure_record_init(c)) return false;
      }
      return true;
    default:
      return false;
  }
}

// Checks whether `node` still contains any identifier referencing `name` whose
// scopes are a superset of `binder_scopes`.
bool has_residual_ref(const syntax::SyntaxObj *node, const std::string &name,
                      const syntax::ScopeSet &binder_scopes) {
  if (!node) return false;
  if (node->is_terminal) {
    return node->text == name && binder_scopes.is_subset_of(node->scopes);
  }
  for (const syntax::SyntaxObj *c : node->children) {
    if (has_residual_ref(c, name, binder_scopes)) return true;
  }
  return false;
}

// Builds a synthetic `let <clone_name> = <rhs> in <body>` node using `clone_scopes`
// on the clone binder (so it cannot collide with or be captured by user bindings).
syntax::SyntaxObj *make_clone_let(const syntax::SyntaxObj *let_tmpl, const std::string &clone_name,
                                  const syntax::ScopeSet &clone_scopes, syntax::SyntaxObj *rhs,
                                  syntax::SyntaxObj *body) {
  syntax::SyntaxObj *out = let_tmpl->clone_shallow();
  out->node_id = syntax::SyntaxObj::next_node_id();
  const size_t bi = static_cast<size_t>(out->core.bind);
  const size_t ri = static_cast<size_t>(out->core.rhs);
  const size_t bodyi = static_cast<size_t>(out->core.body);
  out->children.reserve(let_tmpl->children.size());
  for (size_t i = 0; i < let_tmpl->children.size(); ++i) {
    if (i == ri) {
      out->children.push_back(rhs);
    } else if (i == bodyi) {
      out->children.push_back(body);
    } else if (i == bi) {
      syntax::SyntaxObj *b = let_tmpl->children[bi]->with_scopes(clone_scopes);
      b->text = clone_name;
      syntax::SyntaxObj *leaf = b;
      while (leaf && !leaf->is_terminal && leaf->children.size() == 1) {
        leaf = leaf->children[0];
        leaf->text = clone_name;
      }
      out->children.push_back(b);
    } else {
      out->children.push_back(copy_node(let_tmpl->children[i]));
    }
  }
  return out;
}

syntax::SyntaxObj *make_clone_define(const syntax::SyntaxObj *def_tmpl,
                                     const std::string &clone_name,
                                     const syntax::ScopeSet &clone_scopes,
                                     syntax::SyntaxObj *rhs) {
  syntax::SyntaxObj *out = def_tmpl->clone_shallow();
  out->node_id = syntax::SyntaxObj::next_node_id();
  const size_t bi = static_cast<size_t>(out->core.bind);
  const size_t ri = static_cast<size_t>(out->core.rhs);
  out->children.reserve(def_tmpl->children.size());
  for (size_t i = 0; i < def_tmpl->children.size(); ++i) {
    if (i == ri) {
      out->children.push_back(rhs);
    } else if (i == bi) {
      syntax::SyntaxObj *b = def_tmpl->children[bi]->with_scopes(clone_scopes);
      b->text = clone_name;
      syntax::SyntaxObj *leaf = b;
      while (leaf && !leaf->is_terminal && leaf->children.size() == 1) {
        leaf = leaf->children[0];
        leaf->text = clone_name;
      }
      out->children.push_back(b);
    } else {
      out->children.push_back(copy_node(def_tmpl->children[i]));
    }
  }
  return out;
}

void gather_seq_stmts_local(syntax::SyntaxObj *seq, std::vector<syntax::SyntaxObj *> &out) {
  if (!seq) return;
  if (seq->core.inner >= 0 && static_cast<size_t>(seq->core.inner) < seq->children.size()) {
    std::function<void(syntax::SyntaxObj *)> gather = [&](syntax::SyntaxObj *n) {
      if (!n || n->is_terminal) return;
      if (n->core.kind != parse::CoreFormKind::None) {
        out.push_back(n);
        return;
      }
      for (syntax::SyntaxObj *c : n->children) {
        if (c && c->is_terminal && c->text == ";") continue;
        gather(c);
      }
    };
    gather(seq->children[static_cast<size_t>(seq->core.inner)]);
  } else {
    for (syntax::SyntaxObj *c : seq->children) {
      if (c) out.push_back(c);
    }
  }
}

void collect_record_lambdas(syntax::SyntaxObj *rec_node,
                            std::vector<std::pair<std::string, syntax::SyntaxObj *>> &out) {
  while (rec_node && rec_node->core.kind == parse::CoreFormKind::PassThrough &&
         rec_node->children.size() == 1) {
    rec_node = rec_node->children[0];
  }
  if (!rec_node || rec_node->core.kind != parse::CoreFormKind::Record ||
      rec_node->core.fields < 0 ||
      static_cast<size_t>(rec_node->core.fields) >= rec_node->children.size()) {
    return;
  }
  std::function<void(syntax::SyntaxObj *)> walk = [&](syntax::SyntaxObj *n) {
    if (!n) return;
    if (n->symbol == "field_init" && n->children.size() == 3) {
      if (syntax::SyntaxObj *lam = unwrap_lambda_stx(n->children[2])) {
        out.emplace_back(n->children[0]->text, lam);
      }
      return;
    }
    for (syntax::SyntaxObj *c : n->children) walk(c);
  };
  walk(rec_node->children[static_cast<size_t>(rec_node->core.fields)]);
}

}  // namespace

void Workbench::note_clone_decision(CloneDecision d) const {
  if (!recording_clones()) return;
  d.run = compilation_->attrs_run;
  compilation_->recorder->clone_decision(*compilation_, d);
}

namespace {

std::vector<std::string> clone_names_of(const std::vector<CloneTarget> &clones) {
  std::vector<std::string> out;
  for (const CloneTarget &c : clones) out.push_back(c.name);
  return out;
}

struct ValueSplitPlan {
  std::vector<std::string> tuple_keys;
  std::vector<CloneTarget> clones;
  std::unordered_map<uint64_t, CloneTarget> redirects;
  bool should_split = false;
};

// Groups a function's monomorphic call sites by constant/record-type argument
// tuples for demand-driven value splitting.
ValueSplitPlan plan_value_splits(const ifa_bridge::FnContourInfo &finfo,
                                 const ifa_bridge::AnalysisAttrs &attrs,
                                 const std::string &base_name, syntax::ScopeAllocator &scopes,
                                 bool split_only_constants, bool compact_keys) {
  constexpr size_t kMaxValueSplits = 8;
  ValueSplitPlan plan;
  for (const auto &cs : finfo.call_sites) {
    if (attrs.call_target_count(cs.call_node_id) != 1) continue;
    std::string key;
    bool any_key = false;
    const size_t nparams =
        compact_keys ? finfo.param_node_ids.size()
                     : std::min(finfo.param_node_ids.size(), cs.arg_node_ids.size());
    for (size_t pi = 0; pi < nparams; ++pi) {
      if (compact_keys && pi > 0) key.push_back(',');
      const auto *aa =
          (pi < cs.arg_node_ids.size()) ? attrs.get_raw(cs.arg_node_ids[pi]) : nullptr;
      if (aa && aa->has_const_i64) {
        any_key = true;
        key += (compact_keys ? "c:" : "C:") + std::to_string(aa->const_i64) +
               (compact_keys ? "" : ";");
      } else if (aa && aa->has_const_f64) {
        any_key = true;
        key += (compact_keys ? "c:" : "C:") + ifa_bridge::f64_text(aa->const_f64) +
               (compact_keys ? "" : ";");
      } else if (aa && aa->is_monomorphic && aa->type_names.size() == 1 &&
                 !aa->field_names.empty() && !split_only_constants) {
        any_key = true;
        key += (compact_keys ? "t:" : "T:") + aa->type_names[0] + (compact_keys ? "" : ";");
      } else {
        key += compact_keys ? "*" : "D;";
      }
    }
    if (!any_key) continue;
    size_t gid = plan.tuple_keys.size();
    for (size_t g = 0; g < plan.tuple_keys.size(); ++g) {
      if (plan.tuple_keys[g] == key) {
        gid = g;
        break;
      }
    }
    if (gid == plan.tuple_keys.size()) {
      if (plan.tuple_keys.size() >= kMaxValueSplits) continue;
      plan.tuple_keys.push_back(std::move(key));
      syntax::ScopeSet cscope;
      cscope.add(scopes.fresh(syntax::ScopeKind::Clone));
      plan.clones.push_back(
          CloneTarget{.name = "__c_" + base_name + "_" + std::to_string(gid), .scopes = cscope});
    }
    plan.redirects[cs.call_node_id] = plan.clones[gid];
  }
  plan.should_split = plan.clones.size() >= 2 ||
                      (!plan.clones.empty() && plan.redirects.size() < finfo.call_sites.size());
  return plan;
}

// Hoists any module-level helper definitions emitted during the analysis stage
// (`analysis_emit_definition`) into an enclosing mutually-recursive `Seq` node.
syntax::SyntaxObj *prepend_emitted_definitions(syntax::SyntaxObj *root, bool *out_emitted = nullptr) {
  auto defs = ifa_bridge::take_pending_emitted_definitions();
  if (defs.empty()) return root;
  if (out_emitted) *out_emitted = true;
  auto *seq = new syntax::SyntaxObj();
  seq->node_id = syntax::SyntaxObj::next_node_id();
  seq->symbol = "analysis_emitted_seq";
  seq->core = parse::CoreRuleMeta{.kind = parse::CoreFormKind::Seq};
  seq->children.reserve(defs.size() + 1);
  for (syntax::SyntaxObj *d : defs) {
    while (d && !d->is_terminal && d->core.kind == parse::CoreFormKind::None &&
           d->children.size() == 1) {
      d = d->children[0];
    }
    if (d) seq->children.push_back(d);
  }
  seq->children.push_back(root);
  return seq;
}

}  // namespace

syntax::SyntaxObj *Workbench::expand_analysis_stage_contour_aware(syntax::SyntaxObj *node,
                                                          const parse::DynamicGrammar &gram,
                                                          syntax::ScopeAllocator &scopes,
                                                          const ifa_bridge::AnalysisAttrs &attrs,
                                                          bool allow_demand_reanalyze,
                                                          bool *out_did_reanalyze_split) {
  if (!node) return nullptr;
  using parse::CoreFormKind;
  // A check's split (Step 14 C3) groups calls by constants only.
  auto no_key_reason = [this]() -> const char * {
    return eval_ctx_.split_only_lambdas ? "no call site passes a constant (a check's split)"
                               : "no call site passes a constant or a known record type";
  };

  // When `allow_demand_reanalyze` is true, we are in the pre-reanalysis split pass:
  // look for `let f = fn(params) => body` with >= 2 exclusive call sites passing
  // distinct constant argument tuples, clone `lam` (with fresh node_ids) per constant
  // tuple so the next IFA pass propagates constants through `n + 1`, `g(n)`, etc.!
  if (allow_demand_reanalyze) {
    if (node->core.kind == CoreFormKind::Let && node->core.bind >= 0 && node->core.rhs >= 0 &&
        node->core.body >= 0) {
      size_t bi = static_cast<size_t>(node->core.bind);
      size_t ri = static_cast<size_t>(node->core.rhs);
      size_t bodyi = static_cast<size_t>(node->core.body);
      if (bi < node->children.size() && ri < node->children.size() &&
          bodyi < node->children.size()) {
        syntax::SyntaxObj *lam = unwrap_lambda_stx(node->children[ri]);
        const ifa_bridge::FnContourInfo *finfo = lam ? attrs.get_fn_info(lam->node_id) : nullptr;
        if (lam && eval_ctx_.split_only_lambdas && !eval_ctx_.split_only_lambdas->count(lam->node_id)) finfo = nullptr;
        if (lam && finfo && finfo->call_sites.size() >= 2 && !finfo->param_node_ids.empty()) {
          std::string orig_name = node->children[bi]->text;
          const syntax::ScopeSet orig_binder_scopes = node->children[bi]->scopes;

          // Group exclusive call sites by their tuple of compile-time constant arguments.
          ValueSplitPlan plan = plan_value_splits(*finfo, attrs, orig_name, scopes,
                                                  eval_ctx_.split_only_lambdas != nullptr,
                                                  /*compact_keys=*/false);
          if (recording_clones()) {
            note_clone_decision(CloneDecision{
                .strategy = "value-split-let", .function = orig_name,
                .call_sites = static_cast<int>(finfo->call_sites.size()),
                .groups = static_cast<int>(plan.clones.size()),
                .redirected = static_cast<int>(plan.redirects.size()), .cloned = plan.should_split,
                .reason = plan.should_split ? "" : plan.clones.empty() ? no_key_reason()
                                                      : "one tuple covers every call site",
                .keys = plan.tuple_keys, .clone_names = clone_names_of(plan.clones)});
          }
          if (plan.should_split) {
            syntax::SyntaxObj *body_rewritten =
                rewrite_redirected_calls(node->children[bodyi], plan.redirects);
            if (body_rewritten != node->children[bodyi]) {
              if (eval_ctx_.split_only_lambdas)
                note_clone_calls(eval_ctx_.clone_call_sites, node->children[bodyi], plan.redirects);
              bool need_default = has_residual_ref(body_rewritten, orig_name, orig_binder_scopes);
              syntax::SyntaxObj *exp_body = expand_analysis_stage_contour_aware(
                  body_rewritten, gram, scopes, attrs, true, out_did_reanalyze_split);
              if (!exp_body) return nullptr;

              syntax::SyntaxObj *cur =
                  need_default
                      ? make_clone_let(node, orig_name, orig_binder_scopes,
                                       node->children[ri]->clone(), exp_body)
                      : exp_body;
              for (size_t g = plan.clones.size(); g-- > 0;) {
                cur = make_clone_let(node, plan.clones[g].name, plan.clones[g].scopes,
                                     clone_fresh_ids(node->children[ri]), cur);
              }
              stats_->contour_clones += static_cast<int>(plan.clones.size());
              if (out_did_reanalyze_split) *out_did_reanalyze_split = true;
              return cur;
            }
          }
        } else if (!lam) {
          // Record-stored functions in demand-reanalyze mode (`let ops = { total: fn(...) => ... }`).
          std::vector<std::pair<std::string, syntax::SyntaxObj *>> rec_lams;
          collect_record_lambdas(node->children[ri], rec_lams);
          std::vector<std::pair<CloneTarget, syntax::SyntaxObj *>> hoisted;
          std::unordered_map<uint64_t, CloneTarget> redirects;

          for (const auto &[fname, rlam] : rec_lams) {
            if (eval_ctx_.split_only_lambdas && !eval_ctx_.split_only_lambdas->count(rlam->node_id)) continue;
            const ifa_bridge::FnContourInfo *rfinfo = attrs.get_fn_info(rlam->node_id);
            if (!rfinfo || rfinfo->call_sites.size() < 2 || rfinfo->param_node_ids.empty()) {
              continue;
            }
            ValueSplitPlan plan = plan_value_splits(*rfinfo, attrs, fname, scopes,
                                                    eval_ctx_.split_only_lambdas != nullptr,
                                                    /*compact_keys=*/false);
            if (recording_clones()) {
              note_clone_decision(CloneDecision{
                  .strategy = "value-split-record", .function = fname,
                  .call_sites = static_cast<int>(rfinfo->call_sites.size()),
                  .groups = static_cast<int>(plan.clones.size()),
                  .redirected = static_cast<int>(plan.redirects.size()), .cloned = plan.should_split,
                  .reason = plan.should_split ? "" : plan.clones.empty() ? no_key_reason()
                                                        : "one tuple covers every call site",
                  .keys = plan.tuple_keys, .clone_names = clone_names_of(plan.clones)});
            }
            if (plan.should_split) {
              for (const auto &cl : plan.clones) {
                hoisted.emplace_back(cl, clone_fresh_ids(rlam));
              }
              for (const auto &[cid, tgt] : plan.redirects) redirects[cid] = tgt;
            }
          }

          if (!redirects.empty()) {
            syntax::SyntaxObj *body_rw = rewrite_redirected_calls(node->children[bodyi], redirects);
            if (body_rw != node->children[bodyi]) {
              bool need_default =
                  has_residual_ref(body_rw, node->children[bi]->text, node->children[bi]->scopes) ||
                  !is_pure_record_init(node->children[ri]);
              syntax::SyntaxObj *exp_body = expand_analysis_stage_contour_aware(
                  body_rw, gram, scopes, attrs, true, out_did_reanalyze_split);
              if (!exp_body) return nullptr;
              syntax::SyntaxObj *cur =
                  need_default ? make_clone_let(node, node->children[bi]->text,
                                                node->children[bi]->scopes,
                                                node->children[ri]->clone(), exp_body)
                               : exp_body;
              for (size_t i = hoisted.size(); i-- > 0;) {
                cur = make_clone_let(node, hoisted[i].first.name, hoisted[i].first.scopes,
                                     hoisted[i].second, cur);
              }
              stats_->contour_clones += static_cast<int>(hoisted.size());
              if (out_did_reanalyze_split) *out_did_reanalyze_split = true;
              return cur;
            }
          }
        }
      }
    }

    // Also support demand-driven constant splitting for `def f = fn(...) => ...` inside Seq.
    if (node->core.kind == CoreFormKind::Seq) {
      std::vector<syntax::SyntaxObj *> stmts;
      gather_seq_stmts_local(node, stmts);
      std::vector<syntax::SyntaxObj *> new_stmts;
      std::unordered_map<uint64_t, CloneTarget> all_redirects;
      bool seq_split = false;

      for (syntax::SyntaxObj *s : stmts) {
        syntax::SyntaxObj *u = s;
        while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
          u = u->children[0];
        }
        if (u && u->core.kind == CoreFormKind::Define && u->core.bind >= 0 && u->core.rhs >= 0 &&
            static_cast<size_t>(u->core.bind) < u->children.size() &&
            static_cast<size_t>(u->core.rhs) < u->children.size()) {
          size_t bi = static_cast<size_t>(u->core.bind);
          size_t ri = static_cast<size_t>(u->core.rhs);
          syntax::SyntaxObj *lam = unwrap_lambda_stx(u->children[ri]);
          const ifa_bridge::FnContourInfo *finfo = lam ? attrs.get_fn_info(lam->node_id) : nullptr;
          if (lam && eval_ctx_.split_only_lambdas && !eval_ctx_.split_only_lambdas->count(lam->node_id)) finfo = nullptr;
          if (lam && finfo && finfo->call_sites.size() >= 2 && !finfo->param_node_ids.empty()) {
            std::string orig_name = u->children[bi]->text;
            ValueSplitPlan plan = plan_value_splits(*finfo, attrs, orig_name, scopes,
                                                    eval_ctx_.split_only_lambdas != nullptr,
                                                    /*compact_keys=*/true);
            if (recording_clones()) {
              note_clone_decision(CloneDecision{
                  .strategy = "value-split-def", .function = orig_name,
                  .call_sites = static_cast<int>(finfo->call_sites.size()),
                  .groups = static_cast<int>(plan.clones.size()),
                  .redirected = static_cast<int>(plan.redirects.size()), .cloned = plan.should_split,
                  .reason = plan.should_split ? "" : plan.clones.empty() ? no_key_reason()
                                                        : "one tuple covers every call site",
                  .keys = plan.tuple_keys, .clone_names = clone_names_of(plan.clones)});
            }
            if (plan.should_split) {
              for (const auto &cl : plan.clones) {
                new_stmts.push_back(
                    make_clone_define(u, cl.name, cl.scopes, clone_fresh_ids(u->children[ri])));
              }
              for (const auto &[cid, tgt] : plan.redirects) all_redirects[cid] = tgt;
              stats_->contour_clones += static_cast<int>(plan.clones.size());
              seq_split = true;
            }
          }
        }
        new_stmts.push_back(s);
      }

      if (seq_split) {
        if (eval_ctx_.split_only_lambdas) note_clone_calls(eval_ctx_.clone_call_sites, node, all_redirects);
        auto *flat = new syntax::SyntaxObj();
        flat->node_id = syntax::SyntaxObj::next_node_id();
        flat->symbol = node->symbol;
        flat->text = node->text;
        flat->line = node->line;
        flat->col = node->col;
        flat->end_line = node->end_line;
        flat->end_col = node->end_col;
        flat->core = parse::CoreRuleMeta{.kind = CoreFormKind::Seq, .inner = -1};
        for (syntax::SyntaxObj *s : new_stmts) {
          syntax::SyntaxObj *rw = rewrite_redirected_calls(s, all_redirects);
          rw = expand_analysis_stage_contour_aware(rw, gram, scopes, attrs, true, out_did_reanalyze_split);
          if (!rw) return nullptr;
          flat->children.push_back(rw);
        }
        if (out_did_reanalyze_split) *out_did_reanalyze_split = true;
        return flat;
      }
    }

    syntax::SyntaxObj *out = copy_node(node);
    for (size_t i = 0; i < out->children.size(); ++i) {
      if (out->children[i] && out->children[i]->is_terminal) {
        out->children[i] = out->children[i]->clone();
      } else if (out->children[i]) {
        out->children[i] = expand_analysis_stage_contour_aware(
            out->children[i], gram, scopes, attrs, true, out_did_reanalyze_split);
        if (!out->children[i]) return nullptr;
      }
    }
    return out;
  }

  // Normal analysis-stage pass: head-first macro expansion (so discarded branches like
  // `if_const(1, 42, sum_fields(0))` are never expanded).
  syntax::SyntaxObj *head =
      analysis_stage_.expand_head(node, gram, scopes, &attrs, 0, 64, &grammar_def_);
  if (!head) return nullptr;
  if (head != node) {
    return expand_analysis_stage_contour_aware(head, gram, scopes, attrs, false, nullptr);
  }

  // Check for `let f = fn(params) => body in rest` where IFA split `f` into
  // multiple type/record contours (Case A) or a direct formal constant demand
  // can be specialized in-place (Case B).
  if (node->core.kind == CoreFormKind::Let && node->core.bind >= 0 && node->core.rhs >= 0 &&
      node->core.body >= 0) {
    size_t bi = static_cast<size_t>(node->core.bind);
    size_t ri = static_cast<size_t>(node->core.rhs);
    size_t bodyi = static_cast<size_t>(node->core.body);
    if (bi < node->children.size() && ri < node->children.size() && bodyi < node->children.size()) {
      syntax::SyntaxObj *lam = unwrap_lambda_stx(node->children[ri]);
      const ifa_bridge::FnContourInfo *finfo = lam ? attrs.get_fn_info(lam->node_id) : nullptr;
      if (lam && finfo && !finfo->call_sites.empty()) {
        std::string orig_name = node->children[bi]->text;
        const syntax::ScopeSet orig_binder_scopes = node->children[bi]->scopes;

        // Case A: IFA already split `f` into K > 1 contours.
        if (finfo->contour_count > 1) {
          std::vector<std::string> group_sigs;
          std::vector<syntax::SyntaxObj *> group_lams;
          std::unordered_map<int, size_t> contour_to_group;
          bool all_ok = true;

          for (int ci = 0; ci < finfo->contour_count; ++ci) {
            ifa_bridge::AnalysisAttrs::ScopedView view(&attrs, *finfo, ci);
            syntax::SyntaxObj *exp_lam =
                expand_analysis_stage_contour_aware(lam->clone(), gram, scopes, attrs, false, nullptr);
            if (!exp_lam) {
              all_ok = false;
              break;
            }
            std::string sig = syntax_sig(exp_lam);
            size_t gid = group_sigs.size();
            for (size_t g = 0; g < group_sigs.size(); ++g) {
              if (group_sigs[g] == sig) {
                gid = g;
                break;
              }
            }
            if (gid == group_sigs.size()) {
              group_sigs.push_back(std::move(sig));
              group_lams.push_back(exp_lam);
            }
            contour_to_group[ci] = gid;
          }

          if (recording_clones() && !(all_ok && group_lams.size() > 1)) {
            note_clone_decision(CloneDecision{
                .strategy = "contour-let", .function = orig_name,
                .call_sites = static_cast<int>(finfo->call_sites.size()),
                .groups = static_cast<int>(group_lams.size()), .redirected = 0, .cloned = false,
                .reason = !all_ok ? "a contour failed to expand" : "its contours expand alike"});
          }
          if (all_ok && group_lams.size() > 1) {
            std::unordered_map<uint64_t, std::set<size_t>> call_to_groups;
            for (const auto &cs : finfo->call_sites) {
              if (attrs.call_target_count(cs.call_node_id) != 1) continue;
              if (auto it = contour_to_group.find(cs.contour_idx); it != contour_to_group.end()) {
                call_to_groups[cs.call_node_id].insert(it->second);
              }
            }

            std::vector<CloneTarget> clones;
            clones.reserve(group_lams.size());
            for (size_t g = 0; g < group_lams.size(); ++g) {
              syntax::ScopeSet cs;
              cs.add(scopes.fresh(syntax::ScopeKind::Clone));
              clones.push_back(
                  CloneTarget{.name = "__c_" + orig_name + "_" + std::to_string(g), .scopes = cs});
            }

            std::unordered_map<uint64_t, CloneTarget> redirects;
            for (const auto &[cid, groups] : call_to_groups) {
              if (groups.size() == 1) {
                redirects[cid] = clones[*groups.begin()];
              }
            }
            if (recording_clones()) {
              note_clone_decision(CloneDecision{
                  .strategy = "contour-let", .function = orig_name,
                  .call_sites = static_cast<int>(finfo->call_sites.size()),
                  .groups = static_cast<int>(group_lams.size()),
                  .redirected = static_cast<int>(redirects.size()), .cloned = !redirects.empty(),
                  .reason = redirects.empty() ? "no call site reaches a single group" : "",
                  .clone_names = clone_names_of(clones)});
            }

            if (!redirects.empty()) {
              syntax::SyntaxObj *body_rewritten =
                  rewrite_redirected_calls(node->children[bodyi], redirects);
              if (body_rewritten != node->children[bodyi]) {
                bool need_default = has_residual_ref(body_rewritten, orig_name, orig_binder_scopes);
                syntax::SyntaxObj *default_lam = nullptr;
                if (need_default) {
                  default_lam =
                      expand_analysis_stage_contour_aware(lam->clone(), gram, scopes, attrs, false, nullptr);
                }
                if (!need_default || default_lam) {
                  syntax::SyntaxObj *exp_body = expand_analysis_stage_contour_aware(
                      body_rewritten, gram, scopes, attrs, false, nullptr);
                  if (!exp_body) return nullptr;

                  syntax::SyntaxObj *cur =
                      need_default
                          ? make_clone_let(node, orig_name, orig_binder_scopes, default_lam, exp_body)
                          : exp_body;
                  for (size_t g = group_lams.size(); g-- > 0;) {
                    cur = make_clone_let(node, clones[g].name, clones[g].scopes, group_lams[g], cur);
                  }
                  stats_->contour_clones += static_cast<int>(group_lams.size());
                  return cur;
                }
              }
            }
          }
        }
      }

      // Case A2: Record-stored functions (`let ops = { f: fn(...) => ... } in ops.f(...)`).
      if (!lam) {
        std::vector<std::pair<std::string, syntax::SyntaxObj *>> rec_lams;
        collect_record_lambdas(node->children[ri], rec_lams);
        std::vector<std::pair<CloneTarget, syntax::SyntaxObj *>> hoisted;
        std::unordered_map<uint64_t, CloneTarget> redirects;

        for (const auto &[fname, rlam] : rec_lams) {
          const ifa_bridge::FnContourInfo *finfo = attrs.get_fn_info(rlam->node_id);
          if (!finfo || finfo->contour_count <= 1 || finfo->call_sites.empty()) continue;

          std::vector<std::string> group_sigs;
          std::vector<syntax::SyntaxObj *> group_lams;
          std::unordered_map<int, size_t> contour_to_group;
          bool all_ok = true;
          for (int ci = 0; ci < finfo->contour_count; ++ci) {
            ifa_bridge::AnalysisAttrs::ScopedView view(&attrs, *finfo, ci);
            syntax::SyntaxObj *exp_lam =
                expand_analysis_stage_contour_aware(rlam->clone(), gram, scopes, attrs, false, nullptr);
            if (!exp_lam) {
              all_ok = false;
              break;
            }
            std::string sig = syntax_sig(exp_lam);
            size_t gid = group_sigs.size();
            for (size_t g = 0; g < group_sigs.size(); ++g) {
              if (group_sigs[g] == sig) {
                gid = g;
                break;
              }
            }
            if (gid == group_sigs.size()) {
              group_sigs.push_back(std::move(sig));
              group_lams.push_back(exp_lam);
            }
            contour_to_group[ci] = gid;
          }
          if (!all_ok || group_lams.size() <= 1) {
            if (recording_clones()) {
              note_clone_decision(CloneDecision{
                  .strategy = "contour-record", .function = fname,
                  .call_sites = static_cast<int>(finfo->call_sites.size()),
                  .groups = static_cast<int>(group_lams.size()), .redirected = 0, .cloned = false,
                  .reason = !all_ok ? "a contour failed to expand" : "its contours expand alike"});
            }
            continue;
          }

          std::unordered_map<uint64_t, std::set<size_t>> call_to_groups;
          for (const auto &cs : finfo->call_sites) {
            if (attrs.call_target_count(cs.call_node_id) != 1) continue;
            if (auto it = contour_to_group.find(cs.contour_idx); it != contour_to_group.end()) {
              call_to_groups[cs.call_node_id].insert(it->second);
            }
          }
          std::vector<CloneTarget> clones;
          for (size_t g = 0; g < group_lams.size(); ++g) {
            syntax::ScopeSet cs;
            cs.add(scopes.fresh(syntax::ScopeKind::Clone));
            clones.push_back(
                CloneTarget{.name = "__c_" + fname + "_" + std::to_string(g), .scopes = cs});
            hoisted.emplace_back(clones.back(), group_lams[g]);
          }
          size_t redirected_before = redirects.size();
          for (const auto &[cid, groups] : call_to_groups) {
            if (groups.size() == 1) redirects[cid] = clones[*groups.begin()];
          }
          if (recording_clones()) {
            size_t mine = redirects.size() - redirected_before;
            note_clone_decision(CloneDecision{
                .strategy = "contour-record", .function = fname,
                .call_sites = static_cast<int>(finfo->call_sites.size()),
                .groups = static_cast<int>(group_lams.size()),
                .redirected = static_cast<int>(mine), .cloned = mine > 0,
                .reason = mine ? "" : "no call site reaches a single group",
                .clone_names = clone_names_of(clones)});
          }
        }

        if (!redirects.empty()) {
          syntax::SyntaxObj *body_rw = rewrite_redirected_calls(node->children[bodyi], redirects);
          if (body_rw != node->children[bodyi]) {
            bool need_default =
                has_residual_ref(body_rw, node->children[bi]->text, node->children[bi]->scopes) ||
                !is_pure_record_init(node->children[ri]);
            syntax::SyntaxObj *exp_rhs = nullptr;
            if (need_default) {
              exp_rhs = expand_analysis_stage_contour_aware(node->children[ri]->clone(), gram, scopes, attrs,
                                                    false, nullptr);
              if (!exp_rhs) return nullptr;
            }
            syntax::SyntaxObj *exp_body =
                expand_analysis_stage_contour_aware(body_rw, gram, scopes, attrs, false, nullptr);
            if (!exp_body) return nullptr;

            syntax::SyntaxObj *cur =
                need_default ? make_clone_let(node, node->children[bi]->text,
                                              node->children[bi]->scopes, exp_rhs, exp_body)
                             : exp_body;
            for (size_t i = hoisted.size(); i-- > 0;) {
              cur = make_clone_let(node, hoisted[i].first.name, hoisted[i].first.scopes,
                                   hoisted[i].second, cur);
            }
            stats_->contour_clones += static_cast<int>(hoisted.size());
            return cur;
          }
        }
      }
    }
  }

  // Case A3: Contour cloning for `def f = fn(...) => ...` inside `Seq` blocks.
  if (node->core.kind == CoreFormKind::Seq) {
    std::vector<syntax::SyntaxObj *> stmts;
    gather_seq_stmts_local(node, stmts);
    std::vector<syntax::SyntaxObj *> new_stmts;
    std::unordered_map<uint64_t, CloneTarget> all_redirects;
    bool seq_cloned = false;
    // The originals left out, each with its place in `new_stmts`.
    struct Dropped {
      size_t at;
      syntax::SyntaxObj *stmt;
      std::string name;
      syntax::ScopeSet scopes;
    };
    std::vector<Dropped> dropped;

    for (syntax::SyntaxObj *s : stmts) {
      syntax::SyntaxObj *u = s;
      while (u && u->core.kind == CoreFormKind::PassThrough && u->children.size() == 1) {
        u = u->children[0];
      }
      if (u && u->core.kind == CoreFormKind::Define && u->core.bind >= 0 && u->core.rhs >= 0 &&
          static_cast<size_t>(u->core.bind) < u->children.size() &&
          static_cast<size_t>(u->core.rhs) < u->children.size()) {
        size_t bi = static_cast<size_t>(u->core.bind);
        size_t ri = static_cast<size_t>(u->core.rhs);
        syntax::SyntaxObj *lam = unwrap_lambda_stx(u->children[ri]);
        const ifa_bridge::FnContourInfo *finfo = lam ? attrs.get_fn_info(lam->node_id) : nullptr;
        if (lam && finfo && finfo->contour_count > 1 && !finfo->call_sites.empty()) {
          std::string orig_name = u->children[bi]->text;
          std::vector<std::string> group_sigs;
          std::vector<syntax::SyntaxObj *> group_lams;
          std::unordered_map<int, size_t> contour_to_group;
          bool all_ok = true;
          for (int ci = 0; ci < finfo->contour_count; ++ci) {
            ifa_bridge::AnalysisAttrs::ScopedView view(&attrs, *finfo, ci);
            syntax::SyntaxObj *exp_lam =
                expand_analysis_stage_contour_aware(lam->clone(), gram, scopes, attrs, false, nullptr);
            if (!exp_lam) {
              all_ok = false;
              break;
            }
            std::string sig = syntax_sig(exp_lam);
            size_t gid = group_sigs.size();
            for (size_t g = 0; g < group_sigs.size(); ++g) {
              if (group_sigs[g] == sig) {
                gid = g;
                break;
              }
            }
            if (gid == group_sigs.size()) {
              group_sigs.push_back(std::move(sig));
              group_lams.push_back(exp_lam);
            }
            contour_to_group[ci] = gid;
          }
          if (recording_clones() && !(all_ok && group_lams.size() > 1)) {
            note_clone_decision(CloneDecision{
                .strategy = "contour-def", .function = orig_name,
                .call_sites = static_cast<int>(finfo->call_sites.size()),
                .groups = static_cast<int>(group_lams.size()), .redirected = 0, .cloned = false,
                .reason = !all_ok ? "a contour failed to expand" : "its contours expand alike"});
          }
          if (all_ok && group_lams.size() > 1) {
            std::unordered_map<uint64_t, std::set<size_t>> call_to_groups;
            for (const auto &cs : finfo->call_sites) {
              if (attrs.call_target_count(cs.call_node_id) != 1) continue;
              if (auto it = contour_to_group.find(cs.contour_idx); it != contour_to_group.end()) {
                call_to_groups[cs.call_node_id].insert(it->second);
              }
            }
            std::vector<CloneTarget> clones;
            for (size_t g = 0; g < group_lams.size(); ++g) {
              syntax::ScopeSet cs;
              cs.add(scopes.fresh(syntax::ScopeKind::Clone));
              clones.push_back(
                  CloneTarget{.name = "__c_" + orig_name + "_" + std::to_string(g), .scopes = cs});
            }
            std::unordered_map<uint64_t, CloneTarget> redirects;
            for (const auto &[cid, groups] : call_to_groups) {
              if (groups.size() == 1) redirects[cid] = clones[*groups.begin()];
            }
            if (recording_clones()) {
              note_clone_decision(CloneDecision{
                  .strategy = "contour-def", .function = orig_name,
                  .call_sites = static_cast<int>(finfo->call_sites.size()),
                  .groups = static_cast<int>(group_lams.size()),
                  .redirected = static_cast<int>(redirects.size()), .cloned = !redirects.empty(),
                  .reason = redirects.empty() ? "no call site reaches a single group" : "",
                  .clone_names = clone_names_of(clones)});
            }
            if (!redirects.empty()) {
              for (size_t g = 0; g < group_lams.size(); ++g) {
                new_stmts.push_back(
                    make_clone_define(u, clones[g].name, clones[g].scopes, group_lams[g]));
              }
              for (const auto &[cid, tgt] : redirects) all_redirects[cid] = tgt;
              stats_->contour_clones += static_cast<int>(group_lams.size());
              seq_cloned = true;
              // Only keep the original `def` if any other statement still references it
              // after redirecting calls.
              bool need_default = false;
              for (syntax::SyntaxObj *other : stmts) {
                if (other == s) continue;
                syntax::SyntaxObj *other_rw = rewrite_redirected_calls(other, redirects);
                if (has_residual_ref(other_rw, orig_name, u->children[bi]->scopes)) {
                  need_default = true;
                  break;
                }
              }
              if (!need_default) {
                dropped.push_back(Dropped{new_stmts.size(), s, orig_name, u->children[bi]->scopes});
                continue;
              }
            }
          }
        }
      }
      new_stmts.push_back(s);
    }

    if (seq_cloned) {
      auto *flat = new syntax::SyntaxObj();
      flat->node_id = syntax::SyntaxObj::next_node_id();
      flat->symbol = node->symbol;
      flat->text = node->text;
      flat->line = node->line;
      flat->col = node->col;
      flat->end_line = node->end_line;
      flat->end_col = node->end_col;
      flat->core = parse::CoreRuleMeta{.kind = CoreFormKind::Seq, .inner = -1};
      for (syntax::SyntaxObj *s : new_stmts) {
        syntax::SyntaxObj *rw = rewrite_redirected_calls(s, all_redirects);
        rw = expand_analysis_stage_contour_aware(rw, gram, scopes, attrs, false, nullptr);
        if (!rw) return nullptr;
        flat->children.push_back(rw);
      }
      // An original left out may still be named: by one of its own clones (a
      // recursive call that reaches several groups), or by a call whose
      // expansion is a new node, which no redirect knows. Put it back.
      std::vector<syntax::SyntaxObj *> restored(dropped.size(), nullptr);
      for (bool again = true; again;) {
        again = false;
        for (size_t d = 0; d < dropped.size(); ++d) {
          if (restored[d]) continue;
          auto names_it = [&](const syntax::SyntaxObj *n) {
            return n && has_residual_ref(n, dropped[d].name, dropped[d].scopes);
          };
          if (!std::any_of(flat->children.begin(), flat->children.end(), names_it) &&
              !std::any_of(restored.begin(), restored.end(), names_it))
            continue;
          syntax::SyntaxObj *rw = rewrite_redirected_calls(dropped[d].stmt, all_redirects);
          restored[d] = expand_analysis_stage_contour_aware(rw, gram, scopes, attrs, false, nullptr);
          if (!restored[d]) return nullptr;
          again = true;
        }
      }
      for (size_t d = dropped.size(); d-- > 0;) {
        if (restored[d]) flat->children.insert(flat->children.begin() + static_cast<std::ptrdiff_t>(dropped[d].at), restored[d]);
      }
      return flat;
    }
  }

  syntax::SyntaxObj *out = copy_node(node);
  for (size_t i = 0; i < out->children.size(); ++i) {
    if (out->children[i] && out->children[i]->is_terminal) {
      out->children[i] = out->children[i]->clone();
    } else if (out->children[i]) {
      out->children[i] =
          expand_analysis_stage_contour_aware(out->children[i], gram, scopes, attrs, false, nullptr);
      if (!out->children[i]) return nullptr;
    }
  }
  return out;
}

namespace {

// Silences a speculative analysis: its diagnostics go to a discarding sink,
// and anything IFA itself prints to stderr goes to /dev/null.
struct QuietStderr {
  int saved_fd = -1;
  diag::CollectingSink collected;  // kept for the record (a probe's reason)
  diag::ScopedSink scoped{collected, /*isolate_error_count=*/true};
  QuietStderr() {
    std::fflush(stderr);
    int devnull = ::open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      saved_fd = ::dup(STDERR_FILENO);
      if (saved_fd >= 0) ::dup2(devnull, STDERR_FILENO);
      ::close(devnull);
    }
  }
  ~QuietStderr() {
    if (saved_fd >= 0) {
      std::fflush(stderr);
      ::dup2(saved_fd, STDERR_FILENO);
      ::close(saved_fd);
    }
  }
};

const syntax::SyntaxObj *find_first_amb(const syntax::SyntaxObj *node) {
  if (!node) return nullptr;
  if (node->core.kind == parse::CoreFormKind::Amb) return node;
  for (const syntax::SyntaxObj *c : node->children) {
    if (const syntax::SyntaxObj *found = find_first_amb(c)) return found;
  }
  return nullptr;
}

void collect_all_ambs(const syntax::SyntaxObj *node,
                      std::vector<const syntax::SyntaxObj *> &out) {
  if (!node) return;
  if (node->core.kind == parse::CoreFormKind::Amb) {
    out.push_back(node);
    return;
  }
  for (const syntax::SyntaxObj *c : node->children) {
    collect_all_ambs(c, out);
  }
}

syntax::SyntaxObj *make_neutral_datum(const syntax::SyntaxObj *tmpl) {
  auto *d = new syntax::SyntaxObj();
  d->node_id = syntax::SyntaxObj::next_node_id();
  d->symbol = "[0-9]+";
  d->text = "0";
  d->is_terminal = true;
  d->core.kind = parse::CoreFormKind::Datum;
  if (tmpl) {
    d->line = tmpl->line;
    d->col = tmpl->col;
    d->end_line = tmpl->end_line;
    d->end_col = tmpl->end_col;
  }
  return d;
}

syntax::SyntaxObj *replace_ambs_map(
    syntax::SyntaxObj *node,
    const std::unordered_map<uint64_t, syntax::SyntaxObj *> &replacements) {
  if (!node) return nullptr;
  if (auto it = replacements.find(node->node_id); it != replacements.end()) {
    return it->second;
  }
  syntax::SyntaxObj *out = copy_node(node);
  for (size_t i = 0; i < out->children.size(); ++i) {
    out->children[i] = replace_ambs_map(out->children[i], replacements);
  }
  return out;
}

std::string render_surface(const syntax::SyntaxObj *node) {
  if (!node) return "";
  if (node->core.kind == parse::CoreFormKind::Amb) {
    if (node->children.empty()) return "<amb>";
    return render_surface(node->children[0]) + "|...";
  }
  if (node->is_terminal) return node->text;
  std::string out;
  for (const syntax::SyntaxObj *c : node->children) {
    std::string part = render_surface(c);
    if (part.empty()) continue;
    if (!out.empty() && std::isalnum(static_cast<unsigned char>(out.back())) &&
        std::isalnum(static_cast<unsigned char>(part.front()))) {
      out.push_back(' ');
    }
    out += part;
  }
  return out;
}

std::string summarize_alt(const syntax::SyntaxObj *alt) {
  if (!alt) return "<null>";
  const syntax::SyntaxObj *u = alt;
  while (u && u->core.kind == parse::CoreFormKind::PassThrough && u->children.size() == 1) {
    u = u->children[0];
  }
  if (!u) return alt->symbol;
  std::string surf = render_surface(u);
  // A reading a form macro wrote is named by that form (`jmul`, `jcall`):
  // two readings may expand to the same core form.
  if (!u->origin_macro.empty() && u->origin_macro.find(' ') == std::string::npos) {
    return u->origin_macro + " `" + surf + "`";
  }
  if (u->core.kind != parse::CoreFormKind::None) {
    return std::string(parse::core_form_name(u->core.kind)) + " `" + surf + "`";
  }
  return u->symbol + " `" + surf + "`";
}

// W5 (Step 16 M5): per-call-site disambiguation. An ambiguity no reading
// of which type-checks may be one whose right reading differs between the
// calls of its function (`g(h, y) = h y`, called with a function and with
// a number). Tier 3 decides one reading per syntax site, so the function
// is cloned per call site, each clone with its own copy of the ambiguity,
// and the round starts again. A function called from one place only is
// split at its caller instead (whose clones then call it from as many
// places). Only a top-level `def` of a lambda whose every reference is a
// direct call is split, at most 16 call sites.

const syntax::SyntaxObj *unwrap_single(const syntax::SyntaxObj *n) {
  while (n && !n->is_terminal && n->children.size() == 1) n = n->children[0];
  return n;
}

// The path from `root` down to the node `target` (inclusive), or empty.
bool path_to(syntax::SyntaxObj *root, uint64_t target, std::vector<syntax::SyntaxObj *> &path) {
  if (!root) return false;
  path.push_back(root);
  if (root->node_id == target) return true;
  for (syntax::SyntaxObj *c : root->children) {
    if (c && !c->is_terminal && path_to(c, target, path)) return true;
  }
  path.pop_back();
  return false;
}

// The innermost `def <name> = <lambda>` on `path`, with the index on `path`.
syntax::SyntaxObj *enclosing_fn_def(const std::vector<syntax::SyntaxObj *> &path, size_t below,
                                    size_t *at) {
  for (size_t i = std::min(below, path.size()); i-- > 0;) {
    syntax::SyntaxObj *n = path[i];
    if (n->core.kind == parse::CoreFormKind::Define && n->core.bind >= 0 && n->core.rhs >= 0 &&
        static_cast<size_t>(std::max(n->core.bind, n->core.rhs)) < n->children.size() &&
        unwrap_lambda_stx(n->children[static_cast<size_t>(n->core.rhs)])) {
      *at = i;
      return n;
    }
  }
  return nullptr;
}

struct FnRefs {
  std::vector<syntax::SyntaxObj *> calls;  // App nodes calling it
  int other = 0;                           // references that are not a call's callee
};

void collect_fn_refs(syntax::SyntaxObj *n, const std::string &name, const syntax::ScopeSet &binder,
                     const syntax::SyntaxObj *binder_leaf, FnRefs &out) {
  if (!n) return;
  if (n->is_terminal) {
    if (n != binder_leaf && n->text == name && binder.is_subset_of(n->scopes)) ++out.other;
    return;
  }
  if (n->core.kind == parse::CoreFormKind::App && n->core.fn >= 0 &&
      static_cast<size_t>(n->core.fn) < n->children.size()) {
    const syntax::SyntaxObj *callee = unwrap_single(n->children[static_cast<size_t>(n->core.fn)]);
    if (callee && callee->is_terminal && callee->text == name && binder.is_subset_of(callee->scopes)) {
      out.calls.push_back(n);
      for (size_t i = 0; i < n->children.size(); ++i) {
        if (i != static_cast<size_t>(n->core.fn)) collect_fn_refs(n->children[i], name, binder, binder_leaf, out);
      }
      return;
    }
  }
  for (syntax::SyntaxObj *c : n->children) collect_fn_refs(c, name, binder, binder_leaf, out);
}

bool contains_node(const syntax::SyntaxObj *n, const syntax::SyntaxObj *target) {
  if (!n) return false;
  if (n == target) return true;
  for (const syntax::SyntaxObj *c : n->children) {
    if (contains_node(c, target)) return true;
  }
  return false;
}

// `root` with the function around `amb` cloned per call site, or null.
syntax::SyntaxObj *split_amb_fn_per_call_site(syntax::SyntaxObj *root, const syntax::SyntaxObj *amb,
                                              syntax::ScopeAllocator *scopes, Compilation *comp) {
  if (!scopes || !amb->core.exclusive) return nullptr;
  std::vector<syntax::SyntaxObj *> path;
  if (!path_to(root, amb->node_id, path)) return nullptr;
  size_t below = path.size();
  for (int up = 0; up < 4; ++up) {
    size_t at = 0;
    syntax::SyntaxObj *def = enclosing_fn_def(path, below, &at);
    if (!def) return nullptr;
    syntax::SyntaxObj *binder = def->children[static_cast<size_t>(def->core.bind)];
    const syntax::SyntaxObj *leaf = unwrap_single(binder);
    if (!leaf || !leaf->is_terminal || leaf->text.empty()) return nullptr;
    const std::string name = leaf->text;
    FnRefs refs;
    collect_fn_refs(root, name, leaf->scopes, leaf, refs);
    if (refs.other > 0) return nullptr;
    syntax::SyntaxObj *rhs = def->children[static_cast<size_t>(def->core.rhs)];
    std::vector<syntax::SyntaxObj *> external, internal;
    for (syntax::SyntaxObj *c : refs.calls) (contains_node(rhs, c) ? internal : external).push_back(c);
    if (external.size() == 1) {
      // Split the one caller, so that this function has a call site per clone.
      std::vector<syntax::SyntaxObj *> caller_path;
      if (!path_to(root, external[0]->node_id, caller_path)) return nullptr;
      path = std::move(caller_path);
      below = path.size();
      continue;
    }
    if (external.size() < 2 || external.size() > 16) return nullptr;
    // The `seq` holding the definition, and the statement that is (or wraps) it.
    syntax::SyntaxObj *seq = nullptr;
    for (size_t i = at; i-- > 0;) {
      if (path[i]->core.kind == parse::CoreFormKind::Seq) {
        seq = path[i];
        break;
      }
    }
    if (!seq) return nullptr;
    std::vector<syntax::SyntaxObj *> stmts;
    gather_seq_stmts_local(seq, stmts);
    std::vector<CloneTarget> clones;
    std::unordered_map<uint64_t, CloneTarget> ext_redirects;
    for (size_t k = 0; k < external.size(); ++k) {
      syntax::ScopeSet cs;
      cs.add(scopes->fresh(syntax::ScopeKind::Clone));
      clones.push_back(CloneTarget{.name = "__w5_" + name + "_" + std::to_string(k), .scopes = cs});
      ext_redirects[external[k]->node_id] = clones.back();
    }
    std::vector<syntax::SyntaxObj *> new_stmts;
    bool placed = false;
    for (syntax::SyntaxObj *s : stmts) {
      if (!placed && contains_node(s, def)) {
        for (size_t k = 0; k < clones.size(); ++k) {
          std::unordered_map<uint64_t, CloneTarget> self;
          for (syntax::SyntaxObj *c : internal) self[c->node_id] = clones[k];
          syntax::SyntaxObj *body = clone_fresh_ids(rewrite_redirected_calls(rhs, self));
          new_stmts.push_back(make_clone_define(def, clones[k].name, clones[k].scopes, body));
        }
        placed = true;
        continue;
      }
      new_stmts.push_back(s);
    }
    if (!placed) return nullptr;
    syntax::SyntaxObj *flat = seq->clone_shallow();
    flat->core.inner = -1;
    flat->children.assign(new_stmts.begin(), new_stmts.end());
    syntax::SyntaxObj *out = replace_ambs_map(root, {{seq->node_id, flat}});
    out = rewrite_redirected_calls(out, ext_redirects);
    if (comp && comp->recorder) {
      CloneDecision d{.strategy = "amb-call-site", .function = name,
                      .call_sites = static_cast<int>(external.size()),
                      .groups = static_cast<int>(clones.size()),
                      .redirected = static_cast<int>(external.size()), .cloned = true};
      d.clone_names = clone_names_of(clones);
      d.run = comp->last_run();
      comp->recorder->clone_decision(*comp, d);
    }
    return out;
  }
  return nullptr;
}

// Tier-3 (Analysis-tier) GLR ambiguity disambiguation:
// Resolves independent outermost Amb nodes iteratively in O(k * a) IFA probes
// (replacing other sibling Amb sites with a neutral `0` datum — note that this
// biases neutral probes toward int-typed contexts and greedy round order), and
// recurses into alternatives that contain nested Amb nodes (e.g. `@(@p)`).
// Why the innermost failed resolution failed, for the note of the
// alternative that contains it (M1.5).
thread_local std::string g_nested_why;

syntax::SyntaxObj *resolve_ambs_tier3_impl(syntax::SyntaxObj *root,
                                           ifa_bridge::PrimRegistry *prims, bool quiet,
                                           int nest_depth, Compilation *comp,
                                           syntax::ScopeAllocator *scopes) {
  if (!root || nest_depth > 8) return nullptr;
  int w5_splits = 0;
  // Each round decides at least one ambiguity or ends, so the bound only
  // stops a bug; batches can take a round per link of a chain of readings.
  std::vector<const syntax::SyntaxObj *> all_ambs;
  collect_all_ambs(root, all_ambs);
  int kMaxRounds = std::max<int>(8, static_cast<int>(all_ambs.size()) + 1);

  syntax::SyntaxObj *cur = root;
  for (int round = 0; round < kMaxRounds; ++round) {
    std::vector<const syntax::SyntaxObj *> ambs;
    collect_all_ambs(cur, ambs);
    if (ambs.empty()) return cur;

    bool made_progress = false;
    std::unordered_map<uint64_t, syntax::SyntaxObj *> resolved_this_round;
    // Why each alternative's probe failed (M1.5, Step 16): its first error.
    std::unordered_map<uint64_t, std::vector<std::string>> why_invalid;
    // Ambiguities with more than one valid reading this round. Their probes
    // saw the other ambiguities as a neutral `0`, so a function called only
    // from one of those looked unused; they are probed again once another
    // ambiguity resolves, and reported only when none does.
    std::vector<std::pair<const syntax::SyntaxObj *, std::vector<syntax::SyntaxObj *>>> still_ambiguous;
    // Ambiguities none of whose valid readings the analysis reached.
    std::unordered_set<uint64_t> unreached;

    // Batch probing (W3, Step 16 M2.1). Exclusive ambiguities (at most one
    // reading type-checks, the language's promise) with no ambiguity nested
    // in them are decided together: analyze the program with each at its
    // first reading; an error inside a reading rules that reading out, and
    // the next analysis tries the next one. The first analysis that passes
    // decides them all. An error that falls outside the batch's readings, or
    // an ambiguity that runs out of readings, leaves the rest to the probes
    // below (one ambiguity at a time, as before).
    std::unordered_set<uint64_t> batch_done;
    {
      std::vector<const syntax::SyntaxObj *> batch;
      for (const syntax::SyntaxObj *a : ambs) {
        if (!a->core.exclusive || a->children.size() < 2) continue;
        bool nested = false;
        for (const syntax::SyntaxObj *c : a->children) nested |= find_first_amb(c) != nullptr;
        if (!nested) batch.push_back(a);
      }
      if (batch.size() >= 2) {
        // node id -> (batch index, reading) for every node of every reading
        std::unordered_map<uint64_t, std::pair<size_t, size_t>> owner;
        for (size_t b = 0; b < batch.size(); ++b) {
          for (size_t k = 0; k < batch[b]->children.size(); ++k) {
            std::vector<const syntax::SyntaxObj *> st{batch[b]->children[k]};
            while (!st.empty()) {
              const syntax::SyntaxObj *n = st.back();
              st.pop_back();
              if (!n) continue;
              owner.emplace(n->node_id, std::make_pair(b, k));
              for (const syntax::SyntaxObj *c : n->children) st.push_back(c);
            }
          }
        }
        std::vector<size_t> choice(batch.size(), 0);
        std::vector<bool> active(batch.size(), true);
        // Each analysis that fails rules out at least one reading, so the
        // batch ends within (number of readings) analyses.
        size_t max_iters = 1;
        for (const syntax::SyntaxObj *a : batch) max_iters += a->children.size();
        for (size_t iter = 0; iter < max_iters; ++iter) {
          std::unordered_map<uint64_t, syntax::SyntaxObj *> probe_map = resolved_this_round;
          for (size_t b = 0; b < batch.size(); ++b) {
            if (active[b]) probe_map[batch[b]->node_id] = batch[b]->children[choice[b]];
          }
          for (const syntax::SyntaxObj *a : ambs) {
            if (!probe_map.count(a->node_id)) probe_map[a->node_id] = make_neutral_datum(a);
          }
          syntax::SyntaxObj *cand = replace_ambs_map(cur, probe_map);
          ifa_bridge::AnalysisAttrs probe_attrs;
          bool ok = false;
          std::vector<diag::Diagnostic> errors;
          {
            ifa_bridge::ScopedAnalysisPurpose purpose("amb-batch " + std::to_string(round) + ":" +
                                                      std::to_string(iter));
            QuietStderr q;
            ok = ifa_bridge::analyze_syntax(cand, prims, &probe_attrs);
            errors = std::move(q.collected.diags);
          }
          int run = comp ? comp->last_run() : -1;
          if (ok) {
            bool decided = false;
            for (size_t b = 0; b < batch.size(); ++b) {
              if (!active[b]) continue;
              // Code the analysis never reached type-checks either way: only
              // a reading IFA gave a type is decided here. The probes below
              // report the others as ambiguous, as before.
              const syntax::SyntaxObj *alt = batch[b]->children[choice[b]];
              const ifa_bridge::NodeAttr *at = probe_attrs.get_raw(alt->node_id);
              if (!at || at->type_names.empty()) continue;
              resolved_this_round[batch[b]->node_id] = batch[b]->children[choice[b]];
              batch_done.insert(batch[b]->node_id);
              if (comp && comp->recorder) {
                comp->recorder->amb_probe(*comp, batch[b]->node_id, choice[b], "valid", "", run);
              }
              made_progress = true;
              decided = true;
            }
            // Every ambiguity left is in the batch, at a reading, and the
            // program type-checks without reaching any of them: they are in
            // code it never runs (a library's unused functions), which is
            // neither analyzed nor compiled, so their current readings stand
            // (see the last resort below, which this saves the probes for).
            bool all_members = !decided;
            for (const syntax::SyntaxObj *a : ambs) {
              bool member = false;
              for (size_t b = 0; b < batch.size(); ++b) member |= batch[b] == a && active[b];
              all_members &= member;
            }
            if (all_members) {
              for (size_t b = 0; b < batch.size(); ++b) {
                resolved_this_round[batch[b]->node_id] = batch[b]->children[choice[b]];
                batch_done.insert(batch[b]->node_id);
                if (comp && comp->recorder) {
                  comp->recorder->amb_probe(*comp, batch[b]->node_id, choice[b], "unreached",
                                            "the program never reaches it", run);
                }
              }
              made_progress = true;
            }
            break;
          }
          std::vector<std::string> blamed(batch.size());
          bool any = false;
          for (const auto &d : errors) {
            auto it = owner.find(d.node_id);
            if (it == owner.end()) continue;
            auto [b, k] = it->second;
            if (!active[b] || k != choice[b] || !blamed[b].empty()) continue;
            blamed[b] = d.message.empty() ? "a type error" : d.message;
            any = true;
          }
          if (!any) break;
          // A wrong reading can make a later, right one fail too (its
          // argument has no valid type), so a reading ruled out here may be
          // right after all. An ambiguity that runs out of readings leaves
          // the batch (it stands as the neutral `0`) and is decided in a
          // later round, once the ambiguities it depends on are.
          bool left = false;
          for (size_t b = 0; b < batch.size(); ++b) {
            if (blamed[b].empty()) {
              left |= active[b];
              continue;
            }
            if (comp && comp->recorder) {
              comp->recorder->amb_probe(*comp, batch[b]->node_id, choice[b], "invalid", blamed[b], run);
            }
            if (++choice[b] >= batch[b]->children.size()) active[b] = false;
            left |= active[b];
          }
          if (!left) break;
        }
      }
    }
    // A batch that decided something leaves the rest to the next round's
    // batch, whose program now has those readings in place.
    if (made_progress) {
      cur = replace_ambs_map(cur, resolved_this_round);
      continue;
    }

    for (size_t i = 0; i < ambs.size(); ++i) {
      const syntax::SyntaxObj *amb = ambs[i];
      if (batch_done.count(amb->node_id)) continue;
      std::vector<std::pair<syntax::SyntaxObj *, bool>> valid_alts;  // (node, is_full_tree)
      auto &why = why_invalid[amb->node_id];
      why.assign(amb->children.size(), std::string());
      bool reached_any = false;
      for (size_t alt_i = 0; alt_i < amb->children.size(); ++alt_i) {
        syntax::SyntaxObj *alt = amb->children[alt_i];
        std::unordered_map<uint64_t, syntax::SyntaxObj *> probe_map = resolved_this_round;
        probe_map[amb->node_id] = alt;
        for (size_t m = 0; m < ambs.size(); ++m) {
          if (m == i) continue;
          if (probe_map.find(ambs[m]->node_id) == probe_map.end()) {
            probe_map[ambs[m]->node_id] = make_neutral_datum(ambs[m]);
          }
        }
        syntax::SyntaxObj *cand = replace_ambs_map(cur, probe_map);
        if (find_first_amb(cand) != nullptr) {
          syntax::SyntaxObj *inner_resolved =
              resolve_ambs_tier3_impl(cand, prims, /*quiet=*/true, nest_depth + 1, comp, nullptr);
          if (comp && comp->recorder) {
            comp->recorder->amb_probe(*comp, amb->node_id, alt_i,
                                      inner_resolved ? "valid" : "invalid",
                                      inner_resolved ? "" : "its nested ambiguity did not resolve", -1);
          }
          if (!inner_resolved) {
            why[alt_i] = g_nested_why.empty() ? "no reading of its nested ambiguity is valid"
                                              : g_nested_why;
          }
          if (inner_resolved) {
            if (ambs.size() == 1) {
              valid_alts.emplace_back(inner_resolved, true);
            } else {
              valid_alts.emplace_back(alt, false);
            }
          }
        } else {
          ifa_bridge::AnalysisAttrs probe_attrs;
          bool ok = false;
          std::string reason;
          {
            ifa_bridge::ScopedAnalysisPurpose purpose("amb-probe " + std::to_string(amb->node_id) +
                                                      ":" + std::to_string(alt_i));
            QuietStderr q;
            ok = ifa_bridge::analyze_syntax(cand, prims, &probe_attrs);
            if (!ok && !q.collected.diags.empty()) reason = q.collected.diags.front().message;
          }
          if (comp && comp->recorder) {
            comp->recorder->amb_probe(*comp, amb->node_id, alt_i, ok ? "valid" : "invalid", reason,
                                      comp->last_run());
          }
          if (ok) {
            valid_alts.emplace_back(alt, false);
            const ifa_bridge::NodeAttr *at = probe_attrs.get_raw(alt->node_id);
            if (at && !at->type_names.empty()) reached_any = true;
          } else {
            why[alt_i] = reason;
          }
        }
      }

      if (valid_alts.size() == 1) {
        if (valid_alts[0].second) {
          return valid_alts[0].first;
        }
        resolved_this_round[amb->node_id] = valid_alts[0].first;
        made_progress = true;
      } else if (valid_alts.size() > 1) {
        std::vector<syntax::SyntaxObj *> alts;
        for (const auto &v : valid_alts) alts.push_back(v.first);
        if (!reached_any && !valid_alts[0].second) unreached.insert(amb->node_id);
        still_ambiguous.emplace_back(amb, std::move(alts));
      }
    }

    if (made_progress) {
      cur = replace_ambs_map(cur, resolved_this_round);
      continue;
    }

    // Code the program never reaches is neither analyzed nor compiled, so
    // any reading of it will do. When nothing else resolves and every
    // ambiguity left is one the language marked `exclusive` in such code (a
    // library function this program does not call), take the first reading
    // of each. Not sooner: an unresolved caller makes its callee look
    // unreached.
    if (!still_ambiguous.empty() && nest_depth == 0) {
      bool all_unreached = true;
      for (const auto &[amb, alts] : still_ambiguous) {
        all_unreached &= amb->core.exclusive && unreached.count(amb->node_id) > 0;
      }
      if (all_unreached) {
        for (const auto &[amb, alts] : still_ambiguous) {
          resolved_this_round[amb->node_id] = alts.front();
          if (comp && comp->recorder) {
            comp->recorder->amb_probe(*comp, amb->node_id, 0, "unreached",
                                      "the program never reaches it", -1);
          }
        }
        cur = replace_ambs_map(cur, resolved_this_round);
        continue;
      }
    }

    if (!still_ambiguous.empty()) {
      const auto &[amb, alts] = still_ambiguous.front();
      g_nested_why = diag::strf("'%s' has %zu valid readings", amb->text.c_str(), alts.size());
      if (!quiet) {
        diag::Builder b(diag::Severity::Error, "ambiguity", syntax::range_of(amb), amb->node_id);
        b.printf("unresolved syntax ambiguity for '%s' (%zu of %zu "
                 "alternatives valid)", amb->text.c_str(),
                 alts.size(), amb->children.size());
        for (size_t k = 0; k < alts.size(); ++k) {
          b.note(syntax::range_of(amb), diag::strf("alternative %zu: %s", k + 1,
                                                   summarize_alt(alts[k]).c_str()));
        }
      }
      return nullptr;
    }

    // No Amb resolved in this round (all remaining Amb nodes had 0 valid
    // alternatives). W5: one whose function's calls want different
    // readings is split per call site, and the rounds go on.
    if (nest_depth == 0 && w5_splits < 4) {
      syntax::SyntaxObj *split = nullptr;
      for (const syntax::SyntaxObj *a : ambs) {
        if ((split = split_amb_fn_per_call_site(cur, a, scopes, comp))) break;
      }
      if (split) {
        ++w5_splits;
        cur = split;
        std::vector<const syntax::SyntaxObj *> now;
        collect_all_ambs(cur, now);
        kMaxRounds += static_cast<int>(now.size()) + 1;
        continue;
      }
    }
    {
      const syntax::SyntaxObj *amb = ambs[0];
      const auto &why = why_invalid[amb->node_id];
      std::string nested = "in '" + amb->text + "'";
      for (size_t k = 0; k < amb->children.size(); ++k) {
        std::string kind = summarize_alt(amb->children[k]);
        kind = kind.substr(0, kind.find(' '));
        nested += (k ? "; as " : ": as ") + kind + ": " +
                  (k < why.size() && !why[k].empty() ? why[k] : std::string("invalid"));
      }
      // Keep the innermost failure: an ambiguity whose readings fail only
      // inside a nested one adds nothing to it.
      bool direct = false;
      for (const auto &w : why) direct |= !w.empty() && !w.starts_with("in '");
      if (direct) g_nested_why = std::move(nested);
    }
    if (!quiet) {
      const syntax::SyntaxObj *amb = ambs[0];
      diag::Builder b(diag::Severity::Error, "ambiguity", syntax::range_of(amb), amb->node_id);
      b.printf("unresolved syntax ambiguity for '%s' (0 of %zu "
               "alternatives valid)", amb->text.c_str(),
               amb->children.size());
      const auto &why = why_invalid[amb->node_id];
      for (size_t k = 0; k < amb->children.size(); ++k) {
        std::string line = diag::strf("alternative %zu: %s", k + 1, summarize_alt(amb->children[k]).c_str());
        if (k < why.size() && !why[k].empty()) line += ", rejected: " + why[k];
        b.note(syntax::range_of(amb), line);
      }
    }
    return nullptr;
  }

  if (!quiet) {
    diag::emitf(diag::Severity::Error, "ambiguity", diag::SourceRange{},
                "ambiguity resolution limit exceeded (%d rounds)\n", kMaxRounds);
  }
  return nullptr;
}

syntax::SyntaxObj *resolve_ambs_tier3(syntax::SyntaxObj *root, ifa_bridge::PrimRegistry *prims,
                                      Compilation *comp, syntax::ScopeAllocator *scopes) {
  return resolve_ambs_tier3_impl(root, prims, /*quiet=*/false, 0, comp, scopes);
}

}  // namespace

namespace {

void collect_subtree_ids(const syntax::SyntaxObj *n, std::unordered_set<uint64_t> &out) {
  if (!n) return;
  out.insert(n->node_id);
  for (const syntax::SyntaxObj *c : n->children) collect_subtree_ids(c, out);
}

// The binders of function parameters. A parameter's value comes from the
// caller, so a call through it is never a call to the definition a `check
// call` is for; a `let`, `def` or `fun` of the name is such a definition.
void collect_param_binders(const syntax::SyntaxObj *n, std::unordered_set<uint64_t> &out) {
  if (!n || n->is_terminal) return;
  if (n->core.kind == parse::CoreFormKind::Lambda && n->core.bind >= 0 &&
      static_cast<size_t>(n->core.bind) < n->children.size()) {
    collect_subtree_ids(n->children[static_cast<size_t>(n->core.bind)], out);
  }
  for (const syntax::SyntaxObj *c : n->children) collect_param_binders(c, out);
}

}  // namespace

namespace {

// The functions a check's demands can be answered by splitting (Step 14
// C3): those whose body holds a demanded node, and, transitively, those
// that call one of them (a constant may come from a caller's caller). As
// the node ids of their lambdas.
std::unordered_set<uint64_t> functions_to_split(const syntax::SyntaxObj *root,
                                                const ifa_bridge::AnalysisAttrs &attrs,
                                                const std::unordered_set<uint64_t> &demands) {
  // The innermost lambda around each node.
  std::unordered_map<uint64_t, uint64_t> enclosing;
  auto walk = [&](auto &self, const syntax::SyntaxObj *n, uint64_t lam) -> void {
    if (!n) return;
    if (lam) enclosing[n->node_id] = lam;
    uint64_t inner = lam;
    if (n->core.kind == parse::CoreFormKind::Lambda) {
      inner = n->node_id;
    }
    for (const syntax::SyntaxObj *c : n->children) self(self, c, inner);
  };
  walk(walk, root, 0);
  std::unordered_set<uint64_t> out;
  std::vector<uint64_t> work;
  for (uint64_t d : demands) {
    auto it = enclosing.find(d);
    if (it != enclosing.end() && out.insert(it->second).second) work.push_back(it->second);
  }
  while (!work.empty()) {
    uint64_t lam = work.back();
    work.pop_back();
    const ifa_bridge::FnContourInfo *info = attrs.get_fn_info(lam);
    if (!info) continue;
    for (const auto &cs : info->call_sites) {
      auto it = enclosing.find(cs.call_node_id);
      if (it != enclosing.end() && out.insert(it->second).second) work.push_back(it->second);
    }
  }
  return out;
}

}  // namespace

bool Workbench::StaticCheckEntry::wants(const syntax::SyntaxObj *n) const {
  if (ops.empty()) return true;
  if (!n || n->core.op < 0 || static_cast<size_t>(n->core.op) >= n->children.size()) return false;
  const syntax::SyntaxObj *op = n->children[static_cast<size_t>(n->core.op)];
  while (op && !op->is_terminal && op->children.size() == 1) op = op->children[0];
  return op && std::find(ops.begin(), ops.end(), op->text.str()) != ops.end();
}

bool Workbench::run_static_checks(syntax::SyntaxObj *node, const parse::DynamicGrammar &gram,
                                  syntax::ScopeAllocator &scopes,
                                  const ifa_bridge::AnalysisAttrs &attrs,
                                  const std::unordered_set<uint64_t> *param_binders) {
  if (!node || static_checks_.empty()) return true;
  std::unordered_set<uint64_t> computed;
  if (!param_binders) {
    collect_param_binders(node, computed);
    param_binders = &computed;
  }

  auto run_for_key = [&](const std::string &key, bool is_core_match) -> bool {
    auto it = static_checks_.find(key);
    if (it == static_checks_.end()) return true;
    macro::MacroContext ctx(gram, scopes, node->scopes, &attrs, &analysis_stage_, 0, 64, &grammar_def_);
    for (const auto &entry : it->second) {
      if (is_core_match && entry.kind == CheckKind::Call) continue;
      if (!is_core_match && entry.kind == CheckKind::Core) continue;
      if (is_core_match && !entry.wants(node)) continue;
      if (entry.kind == CheckKind::Program || entry.kind == CheckKind::Output) continue;
      // Checking what analysis macros wrote: only new nodes a macro made,
      // and not a language's check on its own macros' output.
      if (eval_ctx_.checked_nodes) {
        if (node->origin_macro.empty() || eval_ctx_.checked_nodes->seen(node)) continue;
        if (entry.from_lang && made_by_language_only(node)) continue;
      }
      if (!entry.fn(node, ctx)) {
        // Inside a copy a check's split made: the calls that reach it.
        // Through the copies a wrapper's calls are in (`g(0)` -> `h(x)`),
        // to the user's calls.
        std::vector<const std::vector<CloneCall> *> todo;
        if (eval_ctx_.checking_clone_calls) todo.push_back(eval_ctx_.checking_clone_calls);
        for (size_t depth = 0; !todo.empty() && depth < 8; ++depth) {
          std::vector<const std::vector<CloneCall> *> next;
          for (const auto *calls : todo) {
            for (const CloneCall &call : *calls) {
              diag::emitf(diag::Severity::Note, "check", call.at, "in the copy for this call\n");
              if (auto it = eval_ctx_.clone_call_sites.find(call.in_copy); it != eval_ctx_.clone_call_sites.end()) {
                next.push_back(&it->second);
              }
            }
          }
          todo = std::move(next);
        }
        return false;
      }
    }
    return true;
  };

  // Entering a copy a check's split made (`let __c_h_0 = fn … in …`): its
  // right-hand side is checked as that copy.
  const std::vector<CloneCall> *outer_clone = eval_ctx_.checking_clone_calls;
  struct Restore {
    const std::vector<CloneCall> *&slot;
    const std::vector<CloneCall> *saved;
    ~Restore() { slot = saved; }
  } restore{eval_ctx_.checking_clone_calls, outer_clone};
  const syntax::SyntaxObj *clone_rhs = nullptr;
  const std::vector<CloneCall> *clone_calls = nullptr;
  if ((node->core.kind == parse::CoreFormKind::Let || node->core.kind == parse::CoreFormKind::LetRec ||
       node->core.kind == parse::CoreFormKind::Define) &&
      node->core.bind >= 0 && node->core.rhs >= 0 &&
      static_cast<size_t>(node->core.bind) < node->children.size() &&
      static_cast<size_t>(node->core.rhs) < node->children.size() && !eval_ctx_.clone_call_sites.empty()) {
    const syntax::SyntaxObj *b = node->children[static_cast<size_t>(node->core.bind)];
    while (b && !b->is_terminal && b->children.size() == 1) b = b->children[0];
    if (b) {
      if (auto it = eval_ctx_.clone_call_sites.find(b->text); it != eval_ctx_.clone_call_sites.end()) {
        clone_rhs = node->children[static_cast<size_t>(node->core.rhs)];
        clone_calls = &it->second;
      }
    }
  }

  // Every check runs, so a program's mistakes are all reported, not only
  // the first one's (Step 17 M1: one per function of a bad twin).
  bool ok = true;
  if (node->core.kind != parse::CoreFormKind::None) {
    if (!run_for_key(parse::core_form_name(node->core.kind), /*is_core_match=*/true)) ok = false;
  }
  if (node->core.kind == parse::CoreFormKind::App && node->core.fn >= 0 &&
      static_cast<size_t>(node->core.fn) < node->children.size()) {
    const syntax::SyntaxObj *fn_node = node->children[static_cast<size_t>(node->core.fn)];
    // A call through a parameter of the checked name (`fun g(safe_div) =
    // safe_div(10, 0)`) is not a call to the function the check is for.
    bool local = false;
    auto note_binder = [&](const syntax::SyntaxObj *n) {
      if (uint64_t b = attrs.binder_of(n->node_id); b != 0 && param_binders->count(b)) local = true;
    };
    if (fn_node) note_binder(fn_node);
    while (fn_node && !fn_node->is_terminal && fn_node->children.size() == 1) {
      fn_node = fn_node->children[0];
      note_binder(fn_node);
    }
    if (fn_node && fn_node->is_terminal && !local) {
      // A provided name is checked as the name the language provides it as
      // (`provide abs_i as abs;` -> `check call abs_i` checks `abs(...)`).
      std::string key = fn_node->text;
      if (const ifa_bridge::ModuleView *view = prims_.view_for(fn_node->scopes)) {
        if (auto it = view->provided.find(key); it != view->provided.end()) key = it->second;
      }
      if (!run_for_key(key, /*is_core_match=*/false)) ok = false;
    }
  }
  for (syntax::SyntaxObj *c : node->children) {
    if (c && !c->is_terminal) {
      eval_ctx_.checking_clone_calls = c == clone_rhs ? clone_calls : outer_clone;
      if (!run_static_checks(c, gram, scopes, attrs, param_binders)) ok = false;
    }
  }
  return ok;
}

// Step 20: `check program`, on the root of the tree, with the analysis the
// other checks had; and `check output`, on the final program with its own.
bool Workbench::run_program_checks(syntax::SyntaxObj *root, const parse::DynamicGrammar &gram,
                                   syntax::ScopeAllocator &scopes, const ifa_bridge::AnalysisAttrs &attrs,
                                   CheckKind kind) {
  auto it = static_checks_.find(kind == CheckKind::Output ? "output" : "program");
  if (!root || it == static_checks_.end()) return true;
  bool ok = true;
  macro::MacroContext ctx(gram, scopes, root->scopes, &attrs, &analysis_stage_, 0, 64, &grammar_def_);
  for (const auto &entry : it->second)
    if (entry.kind == kind && !entry.fn(root, ctx)) ok = false;
  return ok;
}

std::string Workbench::CheckedNodes::place(const syntax::SyntaxObj *n) {
  std::string key = std::string(n->file ? n->file : "") + ":" + std::to_string(n->line) + ":" +
                    std::to_string(n->col) + ":" + std::to_string(static_cast<int>(n->core.kind)) + ":" +
                    std::string(n->origin_macro);
  if (n->core.kind == parse::CoreFormKind::App && n->core.fn >= 0 &&
      static_cast<size_t>(n->core.fn) < n->children.size()) {
    const syntax::SyntaxObj *f = n->children[static_cast<size_t>(n->core.fn)];
    while (f && !f->is_terminal && f->children.size() == 1) f = f->children[0];
    if (f && f->is_terminal) key += ":" + f->text;
  }
  return key;
}
void Workbench::CheckedNodes::add(const syntax::SyntaxObj *n) {
  ids.insert(n->node_id);
  if (n->line > 0) places.insert(place(n));
}
bool Workbench::CheckedNodes::seen(const syntax::SyntaxObj *n) const {
  return ids.count(n->node_id) || (n->line > 0 && places.count(place(n)));
}

namespace {
void collect_checked(const syntax::SyntaxObj *n, Workbench::CheckedNodes &out) {
  if (!n || n->is_terminal) return;
  out.add(n);
  for (const syntax::SyntaxObj *c : n->children) collect_checked(c, out);
}
}  // namespace

// Gives each node of the tree an id of its own. An analysis records what it
// finds by node id, and the last node with an id wins, so one piece of
// syntax in two places (the copies a split by contour makes, a macro's
// argument used twice) would lose the types of all but one (MU-15). The
// first place keeps the id, and its node; the others are copied.
// `renamed(from, to)` is called for each new node.
template <typename Renamed>
void make_node_ids_unique(syntax::SyntaxObj *root, Renamed &&renamed) {
  std::unordered_set<uint64_t> seen;
  auto walk = [&](auto &self, syntax::SyntaxObj *n) -> void {
    for (syntax::SyntaxObj *&c : n->children) {
      if (!c) continue;
      if (c->node_id != 0 && !seen.insert(c->node_id).second) {
        syntax::SyntaxObj *copy = c->clone_shallow();
        copy->children = c->children;
        copy->node_id = syntax::SyntaxObj::next_node_id();
        seen.insert(copy->node_id);
        renamed(c, copy);
        c = copy;
      }
      self(self, c);
    }
  };
  if (!root) return;
  seen.insert(root->node_id);
  walk(walk, root);
}

namespace {

// Writes once, at the program's top, each local function whose name starts with
// `prefix`, that uses no variable of the program around it, and that is written
// more than once (Step 24 C8): a language's hooks write what they need at each
// place (Own's drops), and every copy is analyzed and compiled. `root` is in the
// tree the rest of the pipeline owns, and is changed in place.
class FunctionSharer {
 public:
  FunctionSharer(syntax::SyntaxObj *root, std::string prefix, syntax::ScopeAllocator &scopes)
      : root_(root), prefix_(std::move(prefix)), scopes_(scopes) {}
  int run() {
    if (!root_ || !(list_ = top_list(root_))) return 0;
    collect(root_);
    // The same ones, the shortest first: what one holds is written before it.
    std::map<std::pair<size_t, std::string>, std::vector<size_t>> same;
    for (size_t i = 0; i < defs_.size(); ++i) {
      std::string sig;
      if (sig_of(defs_[i].fn, sig)) same[{sig.size(), sig}].push_back(i);
    }
    std::vector<syntax::SyntaxObj *> made;
    for (const auto &[sig, at] : same) {
      if (at.size() < 2) continue;
      CloneTarget to;
      to.name = defs_[at[0]].name + "_" + std::to_string(++n_);
      to.scopes.add(scopes_.fresh(syntax::ScopeKind::Clone));
      for (size_t k = 0; k < at.size(); ++k) {
        const Def &d = defs_[at[k]];
        rename(d.fn, d.name, d.scopes, to);
        syntax::SyntaxObj *body = child(d.fn, d.fn->core.body);
        if (k == 0) made.push_back(define_of(d.fn));
        // (What is left of it is what it was for.)
        d.fn->core = {};
        d.fn->core.kind = parse::CoreFormKind::PassThrough;
        d.fn->children.assign(1, body);
      }
    }
    if (made.empty()) return 0;
    list_->children.insert(list_->children.begin(), made.begin(), made.end());
    return static_cast<int>(made.size());
  }

 private:
  struct Def {
    syntax::SyntaxObj *fn;  // the `letrec` (a block's function, when expanded)
    std::string name;
    syntax::ScopeSet scopes;
  };
  static syntax::SyntaxObj *child(const syntax::SyntaxObj *n, int i) {
    return i >= 0 && static_cast<size_t>(i) < n->children.size() ? n->children[static_cast<size_t>(i)] : nullptr;
  }
  static const syntax::SyntaxObj *leaf(const syntax::SyntaxObj *n) {
    while (n && !n->is_terminal && n->children.size() == 1) n = n->children[0];
    return n && n->is_terminal ? n : nullptr;
  }
  // (Not the brackets and commas of a parameter list.)
  static bool is_name(const syntax::SyntaxObj *n) {
    char c = n->is_terminal ? n->text.c_str()[0] : 0;
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
  }
  static bool binds(const syntax::SyntaxObj *n) {
    using K = parse::CoreFormKind;
    K k = n->core.kind;
    return k == K::Let || k == K::LetRec || k == K::Define || k == K::Lambda;
  }
  // The node whose children are the program's statements.
  static syntax::SyntaxObj *top_list(syntax::SyntaxObj *n) {
    while (n->core.kind == parse::CoreFormKind::PassThrough && n->children.size() == 1) n = n->children[0];
    if (n->core.kind != parse::CoreFormKind::Seq) return nullptr;
    if (n->core.inner < 0) return n;
    syntax::SyntaxObj *in = child(n, n->core.inner);
    return in && !in->is_terminal && in->core.kind == parse::CoreFormKind::None ? in : nullptr;
  }
  static syntax::SyntaxObj *define_of(const syntax::SyntaxObj *fn) {
    syntax::SyntaxObj *out = fn->clone_shallow();
    out->node_id = syntax::SyntaxObj::next_node_id();
    out->core = {};
    out->core.kind = parse::CoreFormKind::Define;
    out->core.bind = 0;
    out->core.rhs = 1;
    out->children.clear();
    out->children.push_back(child(fn, fn->core.bind));
    out->children.push_back(child(fn, fn->core.rhs));
    return out;
  }
  void bind_names(const syntax::SyntaxObj *n) {
    if (!n) return;
    if (is_name(n)) {
      names_.bind(n->text.c_str(), n->scopes, n->scopes);
      bound_.insert(n->text.c_str());
    }
    for (const syntax::SyntaxObj *c : n->children) bind_names(c);
  }
  void collect(syntax::SyntaxObj *n) {
    if (!n || n->is_terminal) return;
    if (binds(n)) bind_names(child(n, n->core.bind));
    if (n->core.kind == parse::CoreFormKind::LetRec && child(n, n->core.body) &&
        unwrap_lambda_stx(child(n, n->core.rhs))) {
      const syntax::SyntaxObj *b = leaf(child(n, n->core.bind));
      if (b && std::string_view(b->text.c_str()).starts_with(prefix_)) defs_.push_back({n, b->text.c_str(), b->scopes});
    }
    for (syntax::SyntaxObj *c : n->children) collect(c);
  }
  // The function `fn` binds as text, the same for the same function: a variable is the number
  // of its binder. False if it uses a variable bound outside it.
  bool sig_of(const syntax::SyntaxObj *fn, std::string &out) const {
    const syntax::SyntaxObj *id = child(fn, fn->core.bind), *lam = child(fn, fn->core.rhs);
    std::vector<std::pair<std::string, syntax::ScopeSet>> own;
    auto find = [&](const std::string &name, const syntax::ScopeSet &s) {
      for (size_t i = 0; i < own.size(); ++i)
        if (own[i].first == name && own[i].second == s) return static_cast<int>(i);
      return -1;
    };
    auto bind = [&](auto &self, const syntax::SyntaxObj *n) -> void {
      if (!n) return;
      if (is_name(n) && find(n->text.c_str(), n->scopes) < 0) own.emplace_back(n->text.c_str(), n->scopes);
      for (const syntax::SyntaxObj *c : n->children) self(self, c);
    };
    auto binders = [&](auto &self, const syntax::SyntaxObj *n) -> void {
      if (!n || n->is_terminal) return;
      if (binds(n)) bind(bind, child(n, n->core.bind));
      for (const syntax::SyntaxObj *c : n->children) self(self, c);
    };
    bind(bind, id);
    binders(binders, lam);
    auto write = [&](auto &self, const syntax::SyntaxObj *n) -> bool {
      if (!n) { out += "null;"; return true; }
      out += n->symbol.c_str();
      out += ':' + std::to_string(static_cast<int>(n->core.kind));
      for (const auto &[k, v] : n->props) { out += '@'; out += k.c_str(); out += '=' + std::to_string(v); }
      if (!n->is_terminal) {
        out += '(';
        for (const syntax::SyntaxObj *c : n->children)
          if (!self(self, c)) return false;
        out += ')';
        return true;
      }
      if (is_name(n) && bound_.count(n->text.c_str())) {
        // (One the program binds elsewhere, or ambiguous, is taken for its.)
        auto to = names_.resolve(n->text.c_str(), n->scopes);
        int k = to ? find(n->text.c_str(), *to) : -1;
        if (k < 0) return false;
        out += '#' + std::to_string(k) + ';';
        return true;
      }
      out += '{';
      if (n->scopes.contains(syntax::kWorkbenchInternalScope)) out += "internal ";
      out += std::to_string(std::string_view(n->text.c_str()).size()) + ' ';
      out += n->text.c_str();
      out += '}';
      return true;
    };
    return write(write, id) && write(write, lam);
  }
  void rename(syntax::SyntaxObj *n, const std::string &name, const syntax::ScopeSet &scopes, const CloneTarget &to) {
    if (!n) return;
    if (n->is_terminal && name == n->text.c_str()) {
      auto r = names_.resolve(name, n->scopes);
      if (r && *r == scopes) { n->text = to.name; n->scopes = to.scopes; }
      return;
    }
    for (syntax::SyntaxObj *c : n->children) {
      bool was = c && !c->is_terminal && leaf(c) && name == leaf(c)->text.c_str();
      rename(c, name, scopes, to);
      if (was && leaf(c)->text == to.name.c_str())  // (what wraps the name has its text)
        for (syntax::SyntaxObj *w = c; !w->is_terminal; w = w->children[0]) { w->text = to.name; w->scopes = to.scopes; }
    }
  }

  syntax::SyntaxObj *root_, *list_ = nullptr;
  std::string prefix_;
  syntax::ScopeAllocator &scopes_;
  syntax::BindingEnv<syntax::ScopeSet> names_;
  std::unordered_set<std::string> bound_;  // the names in `names_`
  std::vector<Def> defs_;
  int n_ = 0;
};

}  // namespace

// Is `name`, as provenance gives it, one of the language's macros (a `#lang`
// module's, or the workbench's own)?
bool Workbench::is_language_macro_name(const std::string &name) const {
  auto ours = [&](const std::string &m) {
    return lang_macro_names_.count(m) > 0 || builtin_macro_names_.count(m) > 0;
  };
  if (ours(name)) return true;
  // A form macro appears by its form's name: it is the language's when
  // every form macro that name has stood for is.
  const auto &forms = macro::form_origin_symbols();
  auto it = forms.find(name);
  if (it == forms.end() || it->second.empty()) return false;
  for (const std::string &sym : it->second)
    if (!ours(sym)) return false;
  return true;
}

// Did only the language's macros make `n` (every macro its provenance chain
// names)? A language's checks don't re-check that: what the language's own
// macros write is its implementation. A node any other macro had a hand in
// (the program's, or an imported module's) is checked.
bool Workbench::made_by_language_only(const syntax::SyntaxObj *n) const {
  if (!is_language_macro_name(std::string(n->origin_macro))) return false;
  for (const auto &o : n->outer_origins)
    if (!is_language_macro_name(std::string(o.macro))) return false;
  return true;
}

// Is there, among the nodes a macro made since `seen` (analysis-stage
// output), one a check names: its core form, or a call's callee?
bool Workbench::has_new_check_target(const syntax::SyntaxObj *n, const CheckedNodes &seen) const {
  if (!n || n->is_terminal) return false;
  if (!n->origin_macro.empty() && !seen.seen(n)) {
    if (n->core.kind != parse::CoreFormKind::None) {
      if (auto it = static_checks_.find(parse::core_form_name(n->core.kind)); it != static_checks_.end())
        for (const auto &e : it->second) if (e.wants(n)) return true;
    }
    if (n->core.kind == parse::CoreFormKind::App && n->core.fn >= 0 &&
        static_cast<size_t>(n->core.fn) < n->children.size()) {
      const syntax::SyntaxObj *f = n->children[static_cast<size_t>(n->core.fn)];
      while (f && !f->is_terminal && f->children.size() == 1) f = f->children[0];
      if (f && f->is_terminal) {
        std::string key = f->text;
        if (const ifa_bridge::ModuleView *view = prims_.view_for(f->scopes)) {
          if (auto it = view->provided.find(key); it != view->provided.end()) key = it->second;
        }
        if (static_checks_.count(key)) return true;
      }
    }
  }
  for (const syntax::SyntaxObj *c : n->children)
    if (has_new_check_target(c, seen)) return true;
  return false;
}

// Checks on what analysis macros wrote (`seen`: the nodes the checks saw
// before), with the final program's analysis (`attrs`, or one made here).
bool Workbench::check_analysis_stage_output(syntax::SyntaxObj *final_stx, const parse::DynamicGrammar &gram,
                                            syntax::ScopeAllocator &scopes,
                                            const CheckedNodes &seen,
                                            const ifa_bridge::AnalysisAttrs *attrs) {
  ifa_bridge::AnalysisAttrs own;
  if (!attrs) {
    ifa_bridge::ScopedAnalysisPurpose purpose("analysis-stage-checks");
    if (!ifa_bridge::analyze_syntax(final_stx, &prims_, &own)) return false;
    attrs = &own;
  }
  struct Restore {
    const CheckedNodes *&slot;
    ~Restore() { slot = nullptr; }
  } restore{eval_ctx_.checked_nodes};
  eval_ctx_.checked_nodes = &seen;
  return run_static_checks(final_stx, gram, scopes, *attrs);
}

bool Workbench::prepare_staged_syntax(syntax::SyntaxObj *stx0, const parse::DynamicGrammar &gram,
                                      syntax::ScopeAllocator &scopes, const EvalOptions &opts,
                                      syntax::SyntaxObj **out_final) {
  eval_ctx_.pre_hook_param_modes.clear();
  if (find_first_amb(stx0)) {
    stx0 = resolve_ambs_tier3(stx0, &prims_, compilation_, &scopes);
    if (!stx0) return false;
  }

  syntax::SyntaxObj *final_stx = stx0;
  // The analysis stage reads the analysis of the syntax stage's output. A program that uses no
  // analysis macro and reaches no check would analyze it only to leave the
  // tree unchanged (contour clones group by how the analysis stage expands each
  // contour), so it skips straight to the final analysis. `--dump-attrs` and
  // the explorer's record still want the syntax-stage analysis, and so does a
  // program's own `check` (its "did not match" warning needs round 0).
  auto may_run_checks = [&](const syntax::SyntaxObj *root) -> bool {
    if (static_checks_.empty()) return false;
    auto has = [&](const std::string &key, CheckKind kind, const syntax::SyntaxObj *n) {
      auto it = static_checks_.find(key);
      if (it == static_checks_.end()) return false;
      for (const auto &e : it->second) {
        // As `run_for_key`: a core match skips `Call` checks, a call match `Core` ones.
        if (e.kind != (kind == CheckKind::Core ? CheckKind::Call : CheckKind::Core) &&
            (kind != CheckKind::Core || e.wants(n))) return true;
      }
      return false;
    };
    for (const auto &[target, entries] : static_checks_) {
      for (const auto &e : entries) {
        if (!e.from_lang || e.kind == CheckKind::Program) return true;
      }
    }
    // Mirrors `run_static_checks`'s matching, without the analysis's
    // parameter-binder exclusion (so it may say yes when no check runs).
    std::vector<const syntax::SyntaxObj *> work{root};
    while (!work.empty()) {
      const syntax::SyntaxObj *n = work.back();
      work.pop_back();
      if (!n) continue;
      if (n->core.kind != parse::CoreFormKind::None &&
          has(parse::core_form_name(n->core.kind), CheckKind::Core, n)) {
        return true;
      }
      if (n->core.kind == parse::CoreFormKind::App && n->core.fn >= 0 &&
          static_cast<size_t>(n->core.fn) < n->children.size()) {
        const syntax::SyntaxObj *fn_node = n->children[static_cast<size_t>(n->core.fn)];
        while (fn_node && !fn_node->is_terminal && fn_node->children.size() == 1) {
          fn_node = fn_node->children[0];
        }
        if (fn_node && fn_node->is_terminal) {
          std::string key = fn_node->text;
          if (const ifa_bridge::ModuleView *view = prims_.view_for(fn_node->scopes)) {
            if (auto it = view->provided.find(key); it != view->provided.end()) key = it->second;
          }
          if (has(key, CheckKind::Call, nullptr)) return true;
        }
      }
      for (const syntax::SyntaxObj *c : n->children) {
        if (c && !c->is_terminal) work.push_back(c);
      }
    }
    return false;
  };
  bool recording = compilation_ && compilation_->recorder;
  bool needs_analysis_stage = opts.dump_attrs || recording || analysis_stage_.may_expand(stx0) ||
                      may_run_checks(stx0);
  if (opts.staged && needs_analysis_stage) {
    // Demand splits take a round each (at most 3, as before); W4's rounds
    // take one per level of analysis-stage output that another analysis-stage call reads.
    static constexpr int kMaxFixpointRounds = 16;
    static constexpr int kMaxSplitRounds = 4;
    int split_rounds = 0;
    // Why this round's analysis runs: after a split (cloning), or after a
    // W4 round whose output other analysis-stage calls read.
    std::string round_kind = "clone-round";
    macro::AnalysisRound &r1 = macro::analysis_round();
    r1 = macro::AnalysisRound{};
    r1.active = true;
    struct RoundGuard {
      macro::AnalysisRound &r;
      ~RoundGuard() { r = macro::AnalysisRound{}; }
    } round_guard{r1};
    syntax::SyntaxObj *cur = stx0;
    eval_ctx_.clone_call_sites.clear();
    bool recheck = false;
    CheckedNodes checked_ids;  // the nodes checks saw
    // Before each analysis. A copy of a node the checks saw counts as seen.
    auto unique_ids = [&](syntax::SyntaxObj *tree) {
      make_node_ids_unique(tree, [&](const syntax::SyntaxObj *from, const syntax::SyntaxObj *to) {
        if (checked_ids.ids.count(from->node_id)) checked_ids.ids.insert(to->node_id);
      });
    };
    int check_split_rounds = 0;
    static constexpr int kMaxCheckSplitRounds = 2;
    for (int round = 0; round < kMaxFixpointRounds; ++round) {
      unique_ids(cur);
      ifa_bridge::AnalysisAttrs attrs;
      {
        // Round 0 analyzes the syntax stage's output; later rounds the program with
        // the clones the previous round made (Step 13 R5).
        ifa_bridge::ScopedAnalysisPurpose purpose(round == 0 ? std::string("syntax_stage")
                                                             : round_kind + " " + std::to_string(round));
        bool analyzed = ifa_bridge::analyze_syntax(cur, &prims_, &attrs);
        if (compilation_) {
          compilation_->attrs_run = compilation_->last_run();
          if (compilation_->recorder) {
            compilation_->recorder->analysis_attrs(*compilation_, compilation_->attrs_run, attrs);
          }
        }
        if (!analyzed) return false;
      }
      if (opts.dump_attrs && round == 0) {
        std::fprintf(opts.diag_fp, "=== IFA AnalysisAttrs ===\n");
        dump_attrs_tree_local(cur, attrs, opts.diag_fp);
      }
      // Checks run on the syntax stage's analysis, and again after a split their
      // demands asked for (Step 14 C3).
      if ((round == 0 || recheck) && !static_checks_.empty()) {
        std::unordered_set<std::string> seen_ids;
        auto collect_ids = [&](auto &self, const syntax::SyntaxObj *n) -> void {
          if (!n) return;
          if (n->core.kind == parse::CoreFormKind::Ident) {
            const syntax::SyntaxObj *id = n;
            while (id && !id->is_terminal && id->children.size() == 1) id = id->children[0];
            if (id && id->is_terminal && !id->text.empty()) seen_ids.insert(id->text);
          } else if (n->core.kind == parse::CoreFormKind::App && n->core.fn >= 0 &&
                     static_cast<size_t>(n->core.fn) < n->children.size()) {
            const syntax::SyntaxObj *fn_n = n->children[static_cast<size_t>(n->core.fn)];
            while (fn_n && !fn_n->is_terminal && fn_n->children.size() == 1) fn_n = fn_n->children[0];
            if (fn_n && fn_n->is_terminal && !fn_n->text.empty()) seen_ids.insert(fn_n->text);
          } else if ((n->core.kind == parse::CoreFormKind::Define ||
                      n->core.kind == parse::CoreFormKind::Let ||
                      n->core.kind == parse::CoreFormKind::LetRec) &&
                     n->core.bind >= 0 &&
                     static_cast<size_t>(n->core.bind) < n->children.size()) {
            const syntax::SyntaxObj *b = n->children[static_cast<size_t>(n->core.bind)];
            while (b && !b->is_terminal && b->children.size() == 1) b = b->children[0];
            if (b && b->is_terminal && !b->text.empty()) seen_ids.insert(b->text);
          }
          for (const syntax::SyntaxObj *c : n->children) self(self, c);
        };
        collect_ids(collect_ids, cur);
        for (const auto &[target, entries] : static_checks_) {
          if (round > 0) break;  // warned on the first check
          bool all_call = true;
          bool all_from_lang = true;
          for (const auto &e : entries) {
            if (!e.from_lang) all_from_lang = false;
          }
          if (all_from_lang) continue;
          for (const auto &e : entries) {
            if (e.kind != CheckKind::Call) {
              all_call = false;
              break;
            }
          }
          if (std::all_of(entries.begin(), entries.end(),
                          [](const auto &e) { return e.kind == CheckKind::Program || e.kind == CheckKind::Output; }))
            continue;
          bool is_core = !all_call && parse::is_core_form_name(target);
          if (!is_core && !prims_.has(target) && !seen_ids.count(target)) {
            diag::emitf(diag::Severity::Warning, "check", diag::SourceRange{},
                        "check target '%s' did not match any core form, "
                        "primitive, or function\n",
                        target.c_str());
          }
        }
        attrs.begin_demand_recording();
        bool ok = run_static_checks(cur, gram, scopes, attrs);
        if (ok) ok = run_program_checks(cur, gram, scopes, attrs);
        auto check_demands = attrs.end_demand_recording();
        collect_checked(cur, checked_ids);
        if (!ok) return false;
        recheck = false;
        // A check asked for a constant it could not see (a divisor merged
        // to {0, 5} in a shared contour): split the functions that can
        // make it one, and check the split program. Only those functions,
        // and a bounded number of times, so a check on a value that is
        // simply not constant costs little.
        if (!check_demands.empty() && check_split_rounds < kMaxCheckSplitRounds &&
            round + 1 < kMaxFixpointRounds) {
          std::unordered_set<uint64_t> only = functions_to_split(cur, attrs, check_demands);
          if (!only.empty()) {
            bool did_split = false;
            eval_ctx_.split_only_lambdas = &only;
            syntax::SyntaxObj *split_tree = expand_analysis_stage_contour_aware(
                cur, gram, scopes, attrs, /*allow_demand_reanalyze=*/true, &did_split);
            eval_ctx_.split_only_lambdas = nullptr;
            if (!split_tree) return false;
            if (did_split) {
              ++check_split_rounds;
              cur = split_tree;
              recheck = true;
              round_kind = "check-split-round";
              continue;
            }
          }
        }
      }

      r1.deferred = r1.rewrites = 0;
      r1.asked_final = false;
      r1.waiting.clear();
      r1.waiting_at = nullptr;
      attrs.begin_demand_recording();
      syntax::SyntaxObj *expanded =
          expand_analysis_stage_contour_aware(cur, gram, scopes, attrs, /*allow_demand_reanalyze=*/false);
      auto demands = attrs.end_demand_recording();
      if (!expanded) return false;
      expanded = prepend_emitted_definitions(expanded);

      // An analysis macro demanded a compile-time constant that was not yet
      // known. Clone functions called with distinct constant argument tuples
      // and re-run IFA so constants propagate through expressions (`n + 1`)
      // and nested calls (`g(n)`). This comes first: the round's expansion
      // was made without the constants, so it is dropped.
      if (!demands.empty() && split_rounds < kMaxSplitRounds && round + 1 < kMaxFixpointRounds) {
        bool did_split = false;
        syntax::SyntaxObj *split_tree = expand_analysis_stage_contour_aware(
            cur, gram, scopes, attrs, /*allow_demand_reanalyze=*/true, &did_split);
        if (split_tree && did_split) {
          ++split_rounds;
          cur = split_tree;
          round_kind = "clone-round";
          continue;
        }
      }

      // W4: analysis-stage output that another analysis-stage call reads is analyzed
      // before that call expands (it waited: `deferred`), and a macro that
      // waits for its operands to settle (`analysis_is_final_round`) sees
      // the program again after the others have rewritten theirs. When a
      // round rewrites nothing more, the final round makes it decide.
      const bool last_round = round + 1 == kMaxFixpointRounds;
      if (last_round && !demands.empty() && split_rounds < kMaxSplitRounds) {
        diag::emitf(diag::Severity::Warning, "analysis", diag::SourceRange{},
                    "the analysis stage stopped after %d rounds while an analysis macro "
                    "still asked for a constant the analysis could not give it\n",
                    kMaxFixpointRounds);
      }
      if (!r1.final && last_round && (r1.deferred > 0 || r1.asked_final)) {
        // Out of rounds with a macro still waiting: say which, and make
        // every analysis macro decide now rather than leave its call
        // unexpanded.
        diag::emitf(diag::Severity::Warning, "analysis",
                    r1.waiting_at ? syntax::range_of(r1.waiting_at) : diag::SourceRange{},
                    "the analysis stage stopped after %d rounds while %s was still "
                    "waiting for %s; it decides with what the analysis knows now\n",
                    kMaxFixpointRounds,
                    r1.waiting.empty() ? "an analysis macro" : ("'" + r1.waiting + "'").c_str(),
                    r1.deferred > 0 ? "its arguments to be analyzed"
                                    : "the others to settle (analysis_is_final_round)");
        r1.final = true;
        r1.deferred = r1.rewrites = 0;
        expanded = expand_analysis_stage_contour_aware(cur, gram, scopes, attrs, false);
        if (!expanded) return false;
        expanded = prepend_emitted_definitions(expanded);
      }
      if (!r1.final && round + 1 < kMaxFixpointRounds) {
        if (r1.deferred > 0 || (r1.asked_final && r1.rewrites > 0)) {
          cur = expanded;
          round_kind = "analysis-round";
          continue;
        }
        if (r1.asked_final) {
          r1.final = true;
          r1.deferred = r1.rewrites = 0;
          expanded = expand_analysis_stage_contour_aware(cur, gram, scopes, attrs, false);
          if (!expanded) return false;
          expanded = prepend_emitted_definitions(expanded);
        }
      }
      final_stx = expanded;
      break;
    }

    // What analysis macros wrote is checked too, once they have all decided
    // (the analysis hooks' analysis, when there are hooks, serves both).
    if (final_stx) unique_ids(final_stx);
    // (Before the hooks, whose analysis is the longest, and after what they write.)
    auto share = [&] {
      if (final_stx && !r1.share_prefix.empty()) FunctionSharer(final_stx, r1.share_prefix, scopes).run();
    };
    share();
    bool checks_after = final_stx && !static_checks_.empty() && !checked_ids.empty() &&
                        has_new_check_target(final_stx, checked_ids);
    if (checks_after && !analysis_stage_.has_node_hooks()) {
      if (!check_analysis_stage_output(final_stx, gram, scopes, checked_ids, nullptr)) return false;
    }
    // Analysis hooks (`hook analysis_record`, …; Step 16 M5) run once, after
    // every analysis macro has decided, over the program as analyzed then: a
    // language erases a representation that its checks needed (Calc's
    // units) here.
    if (final_stx && analysis_stage_.has_node_hooks()) {
      ifa_bridge::AnalysisAttrs attrs;
      {
        ifa_bridge::ScopedAnalysisPurpose purpose("analysis-hooks");
        bool analyzed = ifa_bridge::analyze_syntax(final_stx, &prims_, &attrs);
        if (compilation_) {
          compilation_->attrs_run = compilation_->last_run();
          if (compilation_->recorder) {
            compilation_->recorder->analysis_attrs(*compilation_, compilation_->attrs_run, attrs);
          }
        }
        if (!analyzed) return false;
        if (checks_after && !check_analysis_stage_output(final_stx, gram, scopes, checked_ids, &attrs)) return false;
        eval_ctx_.pre_hook_param_modes.clear();
        for (const auto &[id, a] : attrs.all()) {
          if (!a.param_modes.empty()) eval_ctx_.pre_hook_param_modes[id] = a.param_modes;
        }
      }
      r1.final = true;
      final_stx = analysis_stage_.apply_node_hooks(final_stx, gram, scopes, &attrs, &grammar_def_);
      if (!final_stx) return false;
      final_stx = prepend_emitted_definitions(final_stx);
      unique_ids(final_stx);
    }
    if (final_stx && r1.check_output && static_checks_.count("output")) {
      r1.final = true;
      ifa_bridge::AnalysisAttrs attrs;
      ifa_bridge::ScopedAnalysisPurpose purpose("check-output");
      if (!ifa_bridge::analyze_syntax(final_stx, &prims_, &attrs)) return false;
      if (!run_program_checks(final_stx, gram, scopes, attrs, CheckKind::Output)) return false;
    }
    share();
  }

  if (opts.dump_expanded) {
    std::fprintf(opts.diag_fp, "=== Expanded SyntaxObj ===\n");
    syntax::dump_syntax(final_stx, opts.diag_fp);
  }
  *out_final = final_stx;
  return true;
}

bool Workbench::run_staged_and_jit(syntax::SyntaxObj *stx0, const parse::DynamicGrammar &gram,
                                   syntax::ScopeAllocator &scopes, int64_t *out_i64,
                                   ifa_bridge::EvalValue *out_value, const EvalOptions &opts,
                                   ifa_bridge::CompileInfo *out_info,
                                   const std::string *aot_ll_path, InspectResult *out_inspect) {
  ScopedEvalSession active_staged(this);
  struct EvalContextReset {
    EvalContext &ctx;
    EvalContextReset(EvalContext &c) : ctx(c) { ctx.clear(); }
    ~EvalContextReset() { ctx.clear(); }
  } ctx_guard(eval_ctx_);
  syntax::SyntaxObj *final_stx = nullptr;
  if (!prepare_staged_syntax(stx0, gram, scopes, opts, &final_stx)) {
    return false;
  }
  if (Compilation *comp = compilation_) {
    comp->final_program = final_stx;
    if (comp->recorder) comp->recorder->final_program(*comp);
  }
  if (out_inspect) {
    for (const ifa_bridge::AdtDef &adt : prims_.adts()) {
      for (const ifa_bridge::AdtVariant &v : adt.variants) out_inspect->variants.push_back(v);
    }
    ifa_bridge::ScopedAnalysisPurpose purpose("inspect");
    bool analyzed = ifa_bridge::analyze_syntax(final_stx, &prims_, &out_inspect->attrs);
    for (auto &[id, modes] : eval_ctx_.pre_hook_param_modes) out_inspect->attrs.set_param_modes(id, modes);
    if (compilation_ && compilation_->recorder) {
      compilation_->recorder->analysis_attrs(*compilation_, compilation_->last_run(), out_inspect->attrs);
    }
    if (!analyzed) return false;
    out_inspect->ok = true;
    return true;
  }
  struct Probes {  // the program's own code only, not its macros'
    Probes() { const char *e = std::getenv("LANGWB_CHECK_RANGES"); ifa_bridge::set_range_probes(e && *e == '1'); }
    ~Probes() { ifa_bridge::set_range_probes(false); }
  } probes;
  if (aot_ll_path) {
    return ifa_bridge::compile_to_llvm_ir(final_stx, *aot_ll_path, &prims_);
  }
  if (out_value) {
    return ifa_bridge::compile_and_jit_value(final_stx, out_value, &prims_, out_info);
  }
  return ifa_bridge::compile_and_jit_i64(final_stx, out_i64, &prims_, out_info);
}

}  // namespace langwb
