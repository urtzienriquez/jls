#include "tree_sitter/parser.h"

#include <wctype.h>

/// Block comments and immediate parentheses are easy to parse, but strings
/// require extra-attention.
///
/// The main problems that arise when parsing strings are:
/// 1. Triple quoted strings allow single quotes inside. e.g. """ "foo" """.
/// 2. Strings can have arbitrary interpolations, including other strings.
///    e.g. "echo $("foo")"
/// 3. Non-standard string literals don't allow interpolations or escape
///    sequences, but you can always write \" and \`.
/// All of the above also applies to command literals.
enum TokenType {
    BLOCK_COMMENT_REST,
    IMMEDIATE_PAREN,
    IMMEDIATE_BRACKET,
    IMMEDIATE_BRACE,
    IMMEDIATE_STRING_START,
    IMMEDIATE_COMMAND_START,
    IMMEDIATE_PREFIXED_STRING,
    CONTENT_CMD_1,
    CONTENT_CMD_1_RAW,
    CONTENT_CMD_3,
    CONTENT_CMD_3_RAW,
    CONTENT_STR_1,
    CONTENT_STR_1_RAW,
    CONTENT_STR_3,
    CONTENT_STR_3_RAW,
    END_CMD,
    END_STR,
    IMMEDIATE_IDENTIFIER,
};

void *tree_sitter_julia_external_scanner_create() {
    return NULL;
}

void tree_sitter_julia_external_scanner_destroy(void *payload) {}

unsigned tree_sitter_julia_external_scanner_serialize(void *payload, char *buffer) { return 0; }

void tree_sitter_julia_external_scanner_deserialize(void *payload, const char *buffer, unsigned size) {}

// Scanner functions

static void advance(TSLexer *lexer) { lexer->advance(lexer, false); }

static void mark_end(TSLexer *lexer) { lexer->mark_end(lexer); }

static bool scan_content(TSLexer *lexer, TSSymbol content_symbol, char end_char, unsigned n_delim, bool interp) {
    TSSymbol end_symbol = (end_char == '"') ? END_STR : END_CMD;
    bool has_content = false;
    int32_t next;
    while ((next = lexer->lookahead)) {
        mark_end(lexer);
        if (interp && (next == '$' || next == '\\')) {
            lexer->result_symbol = content_symbol;
            return has_content;
        } else if (next == '\\') {
            // Parse backslash in raw strings (check escaped delimiters and '\\')
            advance(lexer);
            next = lexer->lookahead;
            if (next == end_char || next == '\\') {
                lexer->result_symbol = content_symbol;
                return has_content;
            }
        } else {
            bool is_end_delimiter = true;
            for (unsigned i = 1; i <= n_delim; i++) {
                if (lexer->lookahead == end_char) {
                    advance(lexer);
                } else {
                    is_end_delimiter = false;
                    break;
                }
            }
            if (is_end_delimiter) {
                if (has_content) {
                    lexer->result_symbol = content_symbol;
                    return true;
                } else {
                    mark_end(lexer);
                    lexer->result_symbol = end_symbol;
                    return true;
                }
            }
        }
        advance(lexer);
        has_content = true;
    }
    return false;
}

static bool is_identifier_start(int32_t c) {
    return iswalpha(c) || c == '_' || c > 0x7f;
}

static bool is_identifier_char(int32_t c) {
    return is_identifier_start(c) || iswdigit(c) || c == '!';
}

// Can an identifier juxtaposed with a bracketed expression start with this? (letters, not the
// operator symbols that may follow it with no space: (a)⋅b, [1, 2]∈s)
static bool is_juxtaposed_start(int32_t c) {
    if (c < 0x80) return iswalpha(c) || c == '_';
    if (c == 0xD7 || c == 0xF7 || c == 0xB1 || c == 0xAC || c == 0xB7) return false; // × ÷ ± ¬ ·
    if (c >= 0x2010 && c <= 0x209F) return false; // punctuation (‖ † …), primes, super/subscripts
    if (c >= 0x2190 && c <= 0x23FF) return false; // arrows, mathematical operators (∈ ⋅ √), ⌈ ⌊
    if (c >= 0x25A0 && c <= 0x25FF) return false; // geometric shapes (◁ ▷)
    if (c >= 0x27C0 && c <= 0x2BFF) return false; // more operators and arrows (⟂ ⟹ ⨳)
    if (c >= 0x2E00 && c <= 0x2E7F) return false; // supplemental punctuation
    return true;
}

// Words that may follow a bracketed expression with no space: (a)in b, f(x)where T
static bool is_infix_keyword(const char *w) {
    static const char *const keywords[] = {"in", "isa", "where", "for", "if", "end", "else", "elseif", "do",
                                           "outer", "catch", "finally", "begin", NULL};
    for (int i = 0; keywords[i]; i++) {
        const char *a = w, *b = keywords[i];
        while (*a && *a == *b) a++, b++;
        if (!*a && !*b) return true;
    }
    return false;
}

static bool scan_block_comment(TSLexer *lexer) {
    // NOTE: The first `#=` is scanned by tree-sitter
    bool after_eq = false;
    unsigned nesting_depth = 1;
    for (;;) {
        switch (lexer->lookahead) {
            case '=':
                advance(lexer);
                after_eq = true;
                break;
            case '#':
                advance(lexer);
                if (after_eq) {
                    after_eq = false;
                    nesting_depth--;
                    if (nesting_depth == 0) {
                        lexer->result_symbol = BLOCK_COMMENT_REST;
                        return true;
                    }
                } else {
                    after_eq = false;
                    if (lexer->lookahead == '=') {
                        advance(lexer);
                        nesting_depth++;
                    }
                }
                break;
            case '\0':
                return false;
            default:
                advance(lexer);
                after_eq = false;
                break;
        }
    }
}

bool tree_sitter_julia_external_scanner_scan(void *payload, TSLexer *lexer, const bool *valid_symbols) {
    if (valid_symbols[IMMEDIATE_PAREN] && lexer->lookahead == '(') {
        lexer->result_symbol = IMMEDIATE_PAREN;
        return true;
    } else if (valid_symbols[IMMEDIATE_BRACKET] && lexer->lookahead == '[') {
        lexer->result_symbol = IMMEDIATE_BRACKET;
        return true;
    } else if (valid_symbols[IMMEDIATE_BRACE] && lexer->lookahead == '{') {
        lexer->result_symbol = IMMEDIATE_BRACE;
        return true;
    } else if (valid_symbols[IMMEDIATE_STRING_START] && lexer->lookahead == '"') {
        lexer->result_symbol = IMMEDIATE_STRING_START;
        return true;
    } else if (valid_symbols[IMMEDIATE_COMMAND_START] && lexer->lookahead == '`') {
        lexer->result_symbol = IMMEDIATE_COMMAND_START;
        return true;
    }

    if (valid_symbols[BLOCK_COMMENT_REST] && scan_block_comment(lexer)) {
        return true;
    }

    if (valid_symbols[CONTENT_STR_1] && scan_content(lexer, CONTENT_STR_1, '"', 1, true)) {
        return true;
    }

    if (valid_symbols[CONTENT_STR_3] && scan_content(lexer, CONTENT_STR_3, '"', 3, true)) {
        return true;
    }

    if (valid_symbols[CONTENT_CMD_1] && scan_content(lexer, CONTENT_CMD_1, '`', 1, true)) {
        return true;
    }

    if (valid_symbols[CONTENT_CMD_3] && scan_content(lexer, CONTENT_CMD_3, '`', 3, true)) {
        return true;
    }

    if (valid_symbols[CONTENT_STR_1_RAW] && scan_content(lexer, CONTENT_STR_1_RAW, '"', 1, false)) {
        return true;
    }

    if (valid_symbols[CONTENT_STR_3_RAW] && scan_content(lexer, CONTENT_STR_3_RAW, '"', 3, false)) {
        return true;
    }

    if (valid_symbols[CONTENT_CMD_1_RAW] && scan_content(lexer, CONTENT_CMD_1_RAW, '`', 1, false)) {
        return true;
    }

    if (valid_symbols[CONTENT_CMD_3_RAW] && scan_content(lexer, CONTENT_CMD_3_RAW, '`', 3, false)) {
        return true;
    }

    // Zero-width tokens: an identifier immediately followed by a string, e.g. u"K" in (a.b)u"K";
    // an identifier right after a bracketed expression (no space between), e.g. x in (1+2)x
    bool recovering = valid_symbols[CONTENT_STR_1] && valid_symbols[END_CMD];
    bool juxtaposed = valid_symbols[IMMEDIATE_IDENTIFIER] && !recovering && is_juxtaposed_start(lexer->lookahead);
    if ((valid_symbols[IMMEDIATE_PREFIXED_STRING] || juxtaposed) && is_identifier_start(lexer->lookahead)) {
        mark_end(lexer);
        char word[8];
        unsigned n = 0;
        while (is_identifier_char(lexer->lookahead)) {
            if (n < sizeof word - 1) word[n] = lexer->lookahead < 0x80 ? (char)lexer->lookahead : '?';
            n++;
            advance(lexer);
        }
        word[n < sizeof word ? n : sizeof word - 1] = 0;
        if (valid_symbols[IMMEDIATE_PREFIXED_STRING] && lexer->lookahead == '"') {
            lexer->result_symbol = IMMEDIATE_PREFIXED_STRING;
            return true;
        }
        if (juxtaposed && (n >= sizeof word || !is_infix_keyword(word))) {
            lexer->result_symbol = IMMEDIATE_IDENTIFIER;
            return true;
        }
    }

    return false;
}
