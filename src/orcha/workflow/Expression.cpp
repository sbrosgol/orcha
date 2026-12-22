//
// Expression.cpp - parser and evaluator of the composite-activity expression
// language (docs/wf-phase2-composite-activities.md §3).
//

#include "Expression.hpp"

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <limits>
#include <locale>
#include <optional>
#include <sstream>

namespace Orcha::Workflow {

    struct Expression::Node {
        enum class Kind { Literal, Path, Not, And, Or, Compare, Call };
        enum class Root { Inputs, StepName, StepPosition, Secret, Error, Loop };
        struct Segment {
            bool is_index = false;
            std::string key;
            std::size_t index = 0;
        };

        Kind kind = Kind::Literal;
        Json literal;
        // Path
        Root root = Root::Inputs;
        std::string root_name;
        std::size_t position = 0;
        std::vector<Segment> segments;
        std::string display;   // the root as written, for messages ("steps.x")
        std::string base;      // where navigation starts, for messages ("steps.x.output")
        // Compare (operator) / Call (function name)
        std::string op;
        std::vector<std::unique_ptr<Node>> args;
    };

    Expression::~Expression() = default;

    std::string json_type_name(const Json& value) {
        switch (value.type()) {
            case Json::value_t::null: return "null";
            case Json::value_t::boolean: return "boolean";
            case Json::value_t::number_integer:
            case Json::value_t::number_unsigned: return "integer";
            case Json::value_t::number_float: return "number";
            case Json::value_t::string: return "string";
            case Json::value_t::array: return "array";
            case Json::value_t::object: return "object";
            default: return "binary";
        }
    }

    namespace {

        using Node = Expression::Node;

        bool ident_start(char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
        }
        bool ident_char(char c) { return ident_start(c) || (c >= '0' && c <= '9'); }
        bool digit(char c) { return c >= '0' && c <= '9'; }

        struct FunctionSpec {
            const char* name;
            std::size_t arity;
        };
        constexpr FunctionSpec kFunctions[] = {
            {"len", 1}, {"exists", 1}, {"contains", 2}, {"starts_with", 2}, {"lower", 1}, {"upper", 1},
        };

        class Parser {
        public:
            Parser(std::string_view text, ExpressionRefs& refs) : text_(text), refs_(refs) {}

            std::unique_ptr<Node> parse() {
                auto node = parse_or();
                skip_ws();
                if (pos_ < text_.size()) fail("unexpected '" + char_at(pos_) + "'");
                return node;
            }

        private:
            [[noreturn]] void fail(const std::string& what) const {
                throw std::invalid_argument(what + " at position " + std::to_string(pos_ + 1));
            }
            void skip_ws() {
                while (pos_ < text_.size() && (text_[pos_] == ' ' || text_[pos_] == '\t' ||
                                               text_[pos_] == '\n' || text_[pos_] == '\r')) {
                    ++pos_;
                }
            }
            bool match(std::string_view token) {
                skip_ws();
                if (text_.substr(pos_, token.size()) == token) {
                    pos_ += token.size();
                    return true;
                }
                return false;
            }
            void expect(char c) {
                skip_ws();
                if (pos_ >= text_.size() || text_[pos_] != c) fail("expected '" + std::string(1, c) + "'");
                ++pos_;
            }
            void enter() {
                if (++depth_ > Expression::kMaxNesting) {
                    fail("nesting deeper than " + std::to_string(Expression::kMaxNesting));
                }
            }
            void leave() { --depth_; }

            std::string ident() {
                skip_ws();
                if (pos_ >= text_.size() || !ident_start(text_[pos_])) fail("expected a name");
                const std::size_t start = pos_;
                while (pos_ < text_.size() && ident_char(text_[pos_])) ++pos_;
                return std::string(text_.substr(start, pos_ - start));
            }

            static std::unique_ptr<Node> binary(Node::Kind kind, std::string op, std::unique_ptr<Node> a,
                                                std::unique_ptr<Node> b) {
                auto n = std::make_unique<Node>();
                n->kind = kind;
                n->op = std::move(op);
                n->args.push_back(std::move(a));
                n->args.push_back(std::move(b));
                return n;
            }

            std::unique_ptr<Node> parse_or() {
                auto left = parse_and();
                while (match("||")) left = binary(Node::Kind::Or, "||", std::move(left), parse_and());
                return left;
            }
            std::unique_ptr<Node> parse_and() {
                auto left = parse_not();
                while (match("&&")) left = binary(Node::Kind::And, "&&", std::move(left), parse_not());
                return left;
            }
            std::unique_ptr<Node> parse_not() {
                skip_ws();
                if (pos_ < text_.size() && text_[pos_] == '!' &&
                    (pos_ + 1 >= text_.size() || text_[pos_ + 1] != '=')) {
                    ++pos_;
                    enter();
                    auto n = std::make_unique<Node>();
                    n->kind = Node::Kind::Not;
                    n->op = "!";
                    n->args.push_back(parse_not());
                    leave();
                    return n;
                }
                return parse_cmp();
            }
            std::optional<std::string> comparison_op() {
                skip_ws();
                for (const char* op : {"==", "!=", "<=", ">=", "<", ">"}) {
                    if (match(op)) return std::string(op);
                }
                if (text_.substr(pos_, 2) == "in" && (pos_ + 2 >= text_.size() || !ident_char(text_[pos_ + 2]))) {
                    pos_ += 2;
                    return std::string("in");
                }
                return std::nullopt;
            }
            std::unique_ptr<Node> parse_cmp() {
                auto left = parse_value();
                auto op = comparison_op();
                if (!op) return left;
                auto node = binary(Node::Kind::Compare, *op, std::move(left), parse_value());
                const std::size_t at = pos_;
                if (comparison_op()) {
                    pos_ = at;
                    fail("comparisons cannot be chained (use && between them)");
                }
                return node;
            }

            std::unique_ptr<Node> literal(Json value) {
                auto n = std::make_unique<Node>();
                n->kind = Node::Kind::Literal;
                n->literal = std::move(value);
                return n;
            }

            std::string quoted() {
                const char quote = text_[pos_++];
                std::string out;
                while (true) {
                    if (pos_ >= text_.size()) fail("unterminated string");
                    const char c = text_[pos_++];
                    if (c == quote) return out;
                    if (c != '\\') {
                        out += c;
                        continue;
                    }
                    if (pos_ >= text_.size()) fail("unterminated string");
                    switch (const char e = text_[pos_++]) {
                        case 'n': out += '\n'; break;
                        case 't': out += '\t'; break;
                        case '\\': case '\'': case '"': out += e; break;
                        default: --pos_; fail("unknown escape '\\" + char_at(pos_) + "'");
                    }
                }
            }

            std::unique_ptr<Node> number() {
                const std::size_t start = pos_;
                if (text_[pos_] == '-') ++pos_;
                while (pos_ < text_.size() && digit(text_[pos_])) ++pos_;
                bool is_float = false;
                if (pos_ + 1 < text_.size() && text_[pos_] == '.' && digit(text_[pos_ + 1])) {
                    is_float = true;
                    ++pos_;
                    while (pos_ < text_.size() && digit(text_[pos_])) ++pos_;
                }
                if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
                    std::size_t p = pos_ + 1;
                    if (p < text_.size() && (text_[p] == '+' || text_[p] == '-')) ++p;
                    if (p < text_.size() && digit(text_[p])) {
                        is_float = true;
                        pos_ = p;
                        while (pos_ < text_.size() && digit(text_[pos_])) ++pos_;
                    }
                }
                if (pos_ < text_.size() && ident_char(text_[pos_])) fail("invalid number");
                const std::string_view digits = text_.substr(start, pos_ - start);
                if (!is_float) {
                    std::int64_t v = 0;
                    const auto [ptr, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), v);
                    if (ec == std::errc{} && ptr == digits.data() + digits.size()) return literal(Json(v));
                    std::uint64_t u = 0;
                    const auto [uptr, uec] = std::from_chars(digits.data(), digits.data() + digits.size(), u);
                    if (uec == std::errc{} && uptr == digits.data() + digits.size()) return literal(Json(u));
                    // Too large for uint64: keep it as a number, like JSON parsing does.
                }
                std::istringstream in{std::string(digits)};
                in.imbue(std::locale::classic());
                double d = 0;
                in >> d;
                if (!in) fail("invalid number");
                return literal(Json(d));
            }

            /// The character at @p p, whole (a UTF-8 sequence is never split in a message).
            std::string char_at(std::size_t p) const {
                std::size_t end = p + 1;
                while (end < text_.size() && end < p + 4 &&
                       (static_cast<unsigned char>(text_[end]) & 0xC0) == 0x80) ++end;
                return std::string(text_.substr(p, end - p));
            }

            void segments(Node& n) {
                while (pos_ < text_.size()) {
                    if (text_[pos_] == '.' && pos_ + 1 < text_.size() && ident_start(text_[pos_ + 1])) {
                        ++pos_;
                        Node::Segment s;
                        const std::size_t start = pos_;
                        while (pos_ < text_.size() && ident_char(text_[pos_])) ++pos_;
                        s.key = std::string(text_.substr(start, pos_ - start));
                        n.segments.push_back(std::move(s));
                    } else if (text_[pos_] == '[') {
                        ++pos_;
                        skip_ws();
                        Node::Segment s;
                        if (pos_ < text_.size() && (text_[pos_] == '\'' || text_[pos_] == '"')) {
                            s.key = quoted();
                        } else {
                            const std::size_t start = pos_;
                            while (pos_ < text_.size() && digit(text_[pos_])) ++pos_;
                            if (start == pos_) fail("expected an index or a quoted key");
                            const auto [ptr, ec] = std::from_chars(text_.data() + start, text_.data() + pos_, s.index);
                            if (ec != std::errc{}) fail("index out of range");
                            s.is_index = true;
                        }
                        expect(']');
                        n.segments.push_back(std::move(s));
                    } else {
                        break;
                    }
                }
            }

            /// ".output" after a step root; in exists(), may be left out
            /// (exists(steps.vm): the step ran and succeeded).
            void expect_output(const std::string& what, bool bare_ok) {
                if (bare_ok && (pos_ >= text_.size() || text_[pos_] != '.')) return;
                if (pos_ >= text_.size() || text_[pos_] != '.') fail("expected '.output' after '" + what + "'");
                ++pos_;
                if (ident() != "output") fail("expected '.output' after '" + what + "'");
            }

            std::unique_ptr<Node> path(const std::string& root) {
                const bool bare_ok = std::exchange(bare_step_ok_, false);
                auto n = std::make_unique<Node>();
                n->kind = Node::Kind::Path;
                if (root == "inputs") {
                    if (pos_ >= text_.size() || text_[pos_] != '.') fail("expected '.<name>' after 'inputs'");
                    ++pos_;
                    n->root = Node::Root::Inputs;
                    n->root_name = ident();
                    n->display = "inputs." + n->root_name;
                    refs_.inputs.push_back(n->root_name);
                } else if (root == "steps") {
                    if (pos_ >= text_.size() || text_[pos_] != '.') fail("expected '.<name>.output' after 'steps'");
                    ++pos_;
                    n->root = Node::Root::StepName;
                    n->root_name = ident();
                    n->display = "steps." + n->root_name;
                    n->base = n->display + ".output";
                    expect_output(n->display, bare_ok);
                    refs_.names.push_back(n->root_name);
                } else if (root.size() > 4 && root.starts_with("step") &&
                           std::all_of(root.begin() + 4, root.end(), digit)) {
                    std::size_t value = 0;
                    const auto [ptr, ec] = std::from_chars(root.data() + 4, root.data() + root.size(), value);
                    n->root = Node::Root::StepPosition;
                    n->position = ec == std::errc{} ? value : std::numeric_limits<std::size_t>::max();
                    n->display = root;
                    n->base = root + ".output";
                    expect_output(root, bare_ok);
                    refs_.positions.push_back(n->position);
                } else if (root == "secrets") {
                    if (pos_ >= text_.size() || text_[pos_] != '.') fail("expected '.<name>' after 'secrets'");
                    ++pos_;
                    n->root = Node::Root::Secret;
                    n->root_name = ident();
                    n->display = "secrets." + n->root_name;
                    refs_.secrets.push_back(n->root_name);
                } else if (root == "loop" || root == "loops") {
                    // loop.item|index, loops.<name>.item|index; the definition
                    // check refuses them outside a loop (of that name).
                    if (root == "loops") {
                        if (pos_ >= text_.size() || text_[pos_] != '.') fail("expected '.<name>.item' or '.<name>.index' after 'loops'");
                        ++pos_;
                        n->root_name = ident();
                        refs_.loop_names.push_back(n->root_name);
                    } else {
                        refs_.loop = true;
                    }
                    const std::string prefix = root == "loops" ? "loops." + n->root_name : std::string("loop");
                    if (pos_ >= text_.size() || text_[pos_] != '.') fail("expected '.item' or '.index' after '" + prefix + "'");
                    ++pos_;
                    const std::string field = ident();
                    if (field != "item" && field != "index") {
                        fail("'" + prefix + "' has item and index, not '" + field + "'");
                    }
                    n->root = Node::Root::Loop;
                    n->segments.push_back({false, field, 0});
                    n->display = prefix;
                    n->base = prefix;
                } else if (root == "error") {
                    // Allowed in a catch; the definition check refuses it elsewhere.
                    if (pos_ >= text_.size() || text_[pos_] != '.') fail("expected '.message', '.failure' or '.path' after 'error'");
                    ++pos_;
                    n->root = Node::Root::Error;
                    n->root_name = ident();
                    if (n->root_name != "message" && n->root_name != "failure" && n->root_name != "path") {
                        fail("'error' has message, failure and path, not '" + n->root_name + "'");
                    }
                    n->display = "error." + n->root_name;
                    refs_.error = true;
                } else {
                    fail("unknown name '" + root + "' (expected inputs, steps.<name>.output, step<N>.output, "
                         "a literal or a function)");
                }
                segments(*n);
                return n;
            }

            std::unique_ptr<Node> call(const std::string& name) {
                const auto spec = std::find_if(std::begin(kFunctions), std::end(kFunctions),
                                               [&](const FunctionSpec& f) { return name == f.name; });
                if (spec == std::end(kFunctions)) {
                    fail("unknown function '" + name + "' (len, exists, contains, starts_with, lower, upper)");
                }
                auto n = std::make_unique<Node>();
                n->kind = Node::Kind::Call;
                n->op = name;
                expect('(');
                enter();
                skip_ws();
                bare_step_ok_ = name == "exists";
                if (pos_ < text_.size() && text_[pos_] == ')') {
                    ++pos_;
                } else {
                    n->args.push_back(parse_or());
                    while (match(",")) n->args.push_back(parse_or());
                    expect(')');
                }
                leave();
                if (n->args.size() != spec->arity) {
                    fail(name + "() takes " + std::to_string(spec->arity) +
                         (spec->arity == 1 ? " argument" : " arguments"));
                }
                bare_step_ok_ = false;
                if (name == "exists" && n->args[0]->kind != Node::Kind::Path) {
                    fail("exists() takes a path (inputs..., steps.<name>.output...)");
                }
                return n;
            }

            std::unique_ptr<Node> parse_value() {
                skip_ws();
                if (pos_ >= text_.size()) fail("unexpected end of expression");
                const char c = text_[pos_];
                if (c == '(') {
                    ++pos_;
                    enter();
                    auto inner = parse_or();
                    expect(')');
                    leave();
                    return inner;
                }
                if (c == '\'' || c == '"') return literal(Json(quoted()));
                if (digit(c) || (c == '-' && pos_ + 1 < text_.size() && digit(text_[pos_ + 1]))) return number();
                if (!ident_start(c)) fail("unexpected '" + char_at(pos_) + "'");
                const std::size_t start = pos_;
                const std::string name = ident();
                if (name == "null") return literal(Json(nullptr));
                if (name == "true") return literal(Json(true));
                if (name == "false") return literal(Json(false));
                if (name == "in") {
                    pos_ = start;
                    fail("unexpected 'in'");
                }
                skip_ws();
                if (pos_ < text_.size() && text_[pos_] == '(') return call(name);
                pos_ = start + name.size();   // paths continue right after the root, no spaces
                return path(name);
            }

            std::string_view text_;
            ExpressionRefs& refs_;
            std::size_t pos_ = 0;
            int depth_ = 0;
            /// The next path is exists()'s argument: a bare steps.<name> /
            /// step<N> (no ".output") is allowed there.
            bool bare_step_ok_ = false;
        };

        // -------------------------------------------------------------------
        // Evaluation

        const Json& want(const Json& v, bool ok, const std::string& what) {
            if (!ok) throw ExpressionError(what);
            return v;
        }

        Json navigate(const Node& n, const Json& base) {
            const Json* current = &base;
            std::string where = n.base.empty() ? n.display : n.base;
            for (const auto& s : n.segments) {
                if (s.is_index) {
                    if (!current->is_array()) {
                        throw ExpressionError(where + " is " + json_type_name(*current) + ", not an array");
                    }
                    if (s.index >= current->size()) {
                        throw ExpressionError(where + "[" + std::to_string(s.index) + "] does not exist (" +
                                              std::to_string(current->size()) + " elements)");
                    }
                    current = &(*current)[s.index];
                    where += "[" + std::to_string(s.index) + "]";
                } else {
                    if (!current->is_object()) {
                        throw ExpressionError(where + " is " + json_type_name(*current) + ", not an object");
                    }
                    const auto it = current->find(s.key);
                    if (it == current->end()) throw ExpressionError(where + "." + s.key + " does not exist");
                    current = &*it;
                    where += "." + s.key;
                }
            }
            return *current;
        }

        Json eval_path(const Node& n, const ExpressionEnv& env) {
            switch (n.root) {
                case Node::Root::Inputs: {
                    const Json* in = env.inputs();
                    if (!in || !in->is_object()) throw ExpressionError("the workflow declares no inputs");
                    const auto it = in->find(n.root_name);
                    if (it == in->end()) throw ExpressionError(n.display + " does not exist");
                    return navigate(n, *it);
                }
                case Node::Root::StepName:
                case Node::Root::StepPosition: {
                    std::string why;
                    const Json* out = n.root == Node::Root::StepName ? env.step_output(n.root_name, why)
                                                                     : env.step_output(n.position, why);
                    if (!out) throw ExpressionError(n.display + " " + (why.empty() ? "cannot be read" : why));
                    return navigate(n, *out);
                }
                case Node::Root::Error: {
                    const Json* error = env.error();
                    if (!error || !error->is_object() || !error->contains(n.root_name)) {
                        throw ExpressionError(n.display + " is only available inside a catch block");
                    }
                    return navigate(n, error->at(n.root_name));
                }
                case Node::Root::Loop: {
                    const Json* loop = env.loop(n.root_name);
                    if (!loop) throw ExpressionError(n.display + " is only available inside that loop");
                    return navigate(n, *loop);
                }
                case Node::Root::Secret:
                    break;
            }
            throw ExpressionError("secrets cannot be read in expressions");
        }

        /// -1, 0, 1 for two integers of any signedness.
        int compare_integers(const Json& a, const Json& b) {
            const bool a_neg = !a.is_number_unsigned() && a.get<std::int64_t>() < 0;
            const bool b_neg = !b.is_number_unsigned() && b.get<std::int64_t>() < 0;
            if (a_neg != b_neg) return a_neg ? -1 : 1;
            if (a_neg) {
                const auto x = a.get<std::int64_t>(), y = b.get<std::int64_t>();
                return x < y ? -1 : (x > y ? 1 : 0);
            }
            const auto x = a.get<std::uint64_t>(), y = b.get<std::uint64_t>();
            return x < y ? -1 : (x > y ? 1 : 0);
        }

    } // namespace

    bool json_equal(const Json& a, const Json& b) {
        if (a.is_number() && b.is_number()) {
            if (a.is_number_integer() && b.is_number_integer()) return compare_integers(a, b) == 0;
            return a.get<double>() == b.get<double>();
        }
        if (a.is_array() && b.is_array()) {
            if (a.size() != b.size()) return false;
            for (size_t i = 0; i < a.size(); ++i) {
                if (!json_equal(a[i], b[i])) return false;
            }
            return true;
        }
        if (a.is_object() && b.is_object()) {
            if (a.size() != b.size()) return false;
            for (auto it = a.begin(); it != a.end(); ++it) {
                const auto other = b.find(it.key());
                if (other == b.end() || !json_equal(it.value(), *other)) return false;
            }
            return true;
        }
        return a == b;
    }

    namespace {

        bool order(const std::string& op, const Json& a, const Json& b) {
            int c = 0;
            if (a.is_number() && b.is_number()) {
                if (a.is_number_integer() && b.is_number_integer()) {
                    c = compare_integers(a, b);
                } else {
                    const double x = a.get<double>(), y = b.get<double>();
                    c = x < y ? -1 : (x > y ? 1 : 0);
                }
            } else if (a.is_string() && b.is_string()) {
                c = a.get_ref<const std::string&>().compare(b.get_ref<const std::string&>());
                c = c < 0 ? -1 : (c > 0 ? 1 : 0);
            } else {
                throw ExpressionError("cannot compare " + json_type_name(a) + " with " + json_type_name(b) +
                                      " using '" + op + "' (both must be numbers, or both strings)");
            }
            if (op == "<") return c < 0;
            if (op == "<=") return c <= 0;
            if (op == ">") return c > 0;
            return c >= 0;
        }

        bool member(const Json& needle, const Json& haystack, const std::string& what) {
            if (haystack.is_array()) {
                return std::any_of(haystack.begin(), haystack.end(), [&](const Json& e) { return json_equal(e, needle); });
            }
            if (haystack.is_string() && needle.is_string()) {
                return haystack.get_ref<const std::string&>().find(needle.get_ref<const std::string&>()) !=
                       std::string::npos;
            }
            throw ExpressionError(what + " needs an array, or a string in a string; got " + json_type_name(needle) +
                                  " and " + json_type_name(haystack));
        }

        std::size_t code_points(const std::string& s) {
            return static_cast<std::size_t>(std::count_if(s.begin(), s.end(), [](char c) {
                return (static_cast<unsigned char>(c) & 0xC0) != 0x80;
            }));
        }

        Json eval(const Node& n, const ExpressionEnv& env) {
            switch (n.kind) {
                case Node::Kind::Literal:
                    return n.literal;
                case Node::Kind::Path:
                    return eval_path(n, env);
                case Node::Kind::Not: {
                    const Json v = eval(*n.args[0], env);
                    return !want(v, v.is_boolean(), "'!' needs a boolean, got " + json_type_name(v)).get<bool>();
                }
                case Node::Kind::And:
                case Node::Kind::Or: {
                    const bool is_and = n.kind == Node::Kind::And;
                    const Json a = eval(*n.args[0], env);
                    want(a, a.is_boolean(), "'" + n.op + "' needs booleans, got " + json_type_name(a));
                    if (a.get<bool>() != is_and) return a;   // short-circuit
                    const Json b = eval(*n.args[1], env);
                    want(b, b.is_boolean(), "'" + n.op + "' needs booleans, got " + json_type_name(b));
                    return b;
                }
                case Node::Kind::Compare: {
                    const Json a = eval(*n.args[0], env);
                    const Json b = eval(*n.args[1], env);
                    if (n.op == "==") return json_equal(a, b);
                    if (n.op == "!=") return !json_equal(a, b);
                    if (n.op == "in") return member(a, b, "'in'");
                    return order(n.op, a, b);
                }
                case Node::Kind::Call: {
                    if (n.op == "exists") {
                        try {
                            (void)eval_path(*n.args[0], env);
                            return true;
                        } catch (const ExpressionError&) {
                            return false;
                        }
                    }
                    const Json a = eval(*n.args[0], env);
                    if (n.op == "len") {
                        if (a.is_array() || a.is_object()) return a.size();
                        if (a.is_string()) return code_points(a.get_ref<const std::string&>());
                        throw ExpressionError("len() needs a string, array or object, got " + json_type_name(a));
                    }
                    if (n.op == "lower" || n.op == "upper") {
                        want(a, a.is_string(), n.op + "() needs a string, got " + json_type_name(a));
                        std::string s = a.get<std::string>();
                        const bool up = n.op == "upper";
                        for (char& c : s) {
                            if (up && c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
                            if (!up && c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                        }
                        return s;
                    }
                    const Json b = eval(*n.args[1], env);
                    if (n.op == "contains") return member(b, a, "contains()");
                    // starts_with
                    if (!a.is_string() || !b.is_string()) {
                        throw ExpressionError("starts_with() needs two strings, got " + json_type_name(a) + " and " +
                                              json_type_name(b));
                    }
                    return a.get_ref<const std::string&>().starts_with(b.get_ref<const std::string&>());
                }
            }
            throw ExpressionError("invalid expression");
        }

    } // namespace

    std::shared_ptr<const Expression> Expression::parse(std::string_view text) {
        if (text.size() > kMaxLength) {
            throw std::invalid_argument("expression is " + std::to_string(text.size()) + " bytes; at most " +
                                        std::to_string(kMaxLength) + " are allowed");
        }
        std::shared_ptr<Expression> e(new Expression());
        e->text_ = std::string(text);
        Parser parser(e->text_, e->refs_);
        e->root_ = parser.parse();
        return e;
    }

    Json Expression::evaluate(const ExpressionEnv& env) const {
        return eval(*root_, env);
    }

} // namespace Orcha::Workflow
