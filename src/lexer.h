#pragma once
#include "util.h"

typedef uint32_t Id;
enum {
	ID_BUILTIN_NONE,
	ID_BUILTIN_U8,
	ID_BUILTIN_S8,
	ID_BUILTIN_U16,
	ID_BUILTIN_S16,
	ID_BUILTIN_U32,
	ID_BUILTIN_S32,
	ID_BUILTIN_U64,
	ID_BUILTIN_S64,
	ID_BUILTIN_VOID,
	ID_BUILTIN_BOOL,
	ID_BUILTIN_PTR,
	ID_BUILTIN_LEN,
	ID_BUILTIN_HASH_RETURN
};

char *id_get(char *const *table, Id id);

typedef enum {
	TOKEN_NONE,
	TOKEN_EOF,

	TOKEN_COLON,

	TOKEN_LPAREN,
	TOKEN_RPAREN,

	TOKEN_ASSIGN,
	TOKEN_ADD_ASSIGN,
	TOKEN_SUB_ASSIGN,
	TOKEN_MUL_ASSIGN,
	TOKEN_DIV_ASSIGN,

	TOKEN_LCURLY,
	TOKEN_RCURLY,

	TOKEN_SEMICOLON,

	TOKEN_RETURN,

	TOKEN_CONST,
	TOKEN_VAR,
	TOKEN_ABYSS,
	TOKEN_FN,

	TOKEN_IDENT,
	TOKEN_INT_LIT,
	TOKEN_CHAR_LIT,
	TOKEN_STRING_LIT,
	TOKEN_ZSTRING_LIT,
	TOKEN_CSTRING_LIT,

	TOKEN_STAR,
	TOKEN_FSLASH,
	TOKEN_PLUS,
	TOKEN_MINUS,

	TOKEN_COMMA,

	TOKEN_AMPERSAND,

	TOKEN_UNDERSCORE,

	TOKEN_LSQUARE,
	TOKEN_RSQUARE,

	TOKEN_PERIOD,

	TOKEN_STRUCT,

	TOKEN_DISCARD,

	TOKEN_TYPEDEF,
	TOKEN_ARROW,

	TOKEN_COMP_EQ,
	TOKEN_COMP_GE,
	TOKEN_COMP_LE,
	TOKEN_COMP_NE,
	TOKEN_COMP_GT,
	TOKEN_COMP_LT,

	TOKEN_LOGIC_AND,
	TOKEN_LOGIC_OR,
	TOKEN_LOGIC_NOT,

	TOKEN_BIT_OR,

	TOKEN_IF,
	TOKEN_ELSE,

	TOKEN_HASH_EXTERN,
	TOKEN_HASH_PRE,
	TOKEN_HASH_POST
} TokenType;

typedef struct {
	char *file;
	uint32_t line;
	uint32_t col;
} DebugInfo;

typedef union {
	TokenType type;

	struct {
		TokenType type;
		DebugInfo debug_info;
	} debug;

	struct {
		TokenType type;
		DebugInfo debug_info;
		Id id;
	} ident;

	struct {
		TokenType type;
		DebugInfo debug_info;
		intmax_t val;
	} int_lit;

	struct {
		TokenType type;
		DebugInfo debug_info;
		size_t id;
	} string_lit;

	struct {
		TokenType type;
		DebugInfo debug_info;
		char val;
	} char_lit;
} Token;

typedef struct {
	char *file_contents;
	size_t file_length;
	char *file_path;
} Lexer;

void lexer_init(Lexer *lex, char *file_path, Error *err);
void lexer_clean(Lexer *lex);
void lexer_clean_strings(char **identifiers, size_t identifier_count);

void lexer_tokenize(
	Lexer *lex,
	Token **tokens, size_t *token_count,
	char ***identifiers, size_t *identifier_count,
	char ***strings, size_t *string_count,
	Error *err
);

void lexer_print_token_to_file(
	FILE *file,
	Token const *tok,
	char *const *identifiers,
	char *const *strings
);

void lexer_print_debug_to_file(FILE *file, DebugInfo const *debug);
