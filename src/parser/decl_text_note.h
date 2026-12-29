/* decl_text_note.h: how the parser notes a declaration (decl_text.h). */
#ifndef IRON_DECL_TEXT_NOTE_H
#define IRON_DECL_TEXT_NOTE_H

#include "lexer/lexer.h"
#include "parser/ast.h"
#include "parser/decl_text.h"

/* The text of `decls` (a declaration and, for an object, its methods), which
 * is tokens[0 .. count); sets the `text` of its functions and methods. */
Iron_DeclText *iron_decl_text_note(Iron_Arena *arena, const Iron_Token *tokens, int count,
                                   const char *file, bool is_instance, Iron_Node **decls,
                                   int decl_count);

#endif
