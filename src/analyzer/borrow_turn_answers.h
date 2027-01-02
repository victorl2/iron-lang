/* borrow_turn_answers.h: may all that two turns assumed be so at once? (#4173)
 * borrow_turn_run.c names each value it does not know. Here is kept what such a
 * name stands for: a number that a caller gives, how many there are in a list, or
 * what is calculated from these. Then it is tried whether there are numbers for
 * which every answer is right. */
#ifndef IRON_BORROW_TURN_ANSWERS_H
#define IRON_BORROW_TURN_ANSWERS_H

#include "parser/ast.h"

#include <stdbool.h>
#include <stdint.h>

struct Iron_Type;

typedef enum {
    IRON_TERM_NONE,      /* two things have this name, or it is not told what it is */
    IRON_TERM_CONSTANT,  /* `n`; of a `Float` its place among them (iron_turn_number_of), and `op` 1 where its last digits are not known, of a string its name, and `path` the text */
    IRON_TERM_NUMBER,    /* found at a place, as are the next three */
    IRON_TERM_LENGTH,    /* never less than none */
    IRON_TERM_FLAG,
    IRON_TERM_WORD,      /* a string, or which variant an enum is: it is only held against another one */
    IRON_TERM_REAL,      /* a `Float` that is found at a place */
    IRON_TERM_SUM,       /* `a op b`, or a comparison of the two */
    IRON_TERM_CALL       /* what the function `path` of the library gives for `a`, `b` and `c` (0: it has no more) */
} Iron_TermKind;

/* ANY: it is no place, but what a clock says or how many rounds a loop has, which
 * may be any number. OUTSIDE: what a file, the environment or a random number is, which may be
 * any value from `a` to `b` (constants; 0: no bound), whatever the others are. */
typedef enum { IRON_PART_VALUE, IRON_PART_LENGTH, IRON_PART_THERE, IRON_PART_VARIANT, IRON_PART_ANY, IRON_PART_OUTSIDE } Iron_TermPart;

typedef struct {
    Iron_TermKind           kind;
    int                     op;      /* a token */
    uint64_t                a, b, c;
    long long               n;
    const struct Iron_Type *type;    /* of the number, or of the sum; NULL: an `Int` */
    const Iron_Node        *decl;    /* the name from outside the loop that leads to the place; NULL: a global */
    const char             *path;    /* the place */
    Iron_TermPart           part;    /* what of it */
} Iron_TurnTerm;

typedef struct { uint64_t key; Iron_TurnTerm value; } Iron_TurnTermOf;   /* stb_ds hash map */

/* `of op n`, which is `value`; IRON_TOK_EOF: `of` itself is `value`. `turns`: it
 * says how many turns there are. */
typedef struct { uint64_t of; int op; long long n; bool value, turns; } Iron_TurnClaim;

/* A place whose value is known: `n`, or what has the name `as` when that is not 0. `text`: of a string. */
typedef struct { uint64_t key; long long n; uint64_t as; const char *text; } Iron_TurnPinned;

/* Which one of all numbers that a `Float` can be: the lesser one has the lesser place. */
long long iron_turn_number_of(double is);
double iron_turn_real_at(long long n);

/* The functions of a CALL that are not in the library: a cast to the type of the term, `-x`, and a
 * string with what is put after it. */
#define IRON_CALL_CAST  "cast"
#define IRON_CALL_MINUS "-"
#define IRON_CALL_TEXT  "text"

typedef enum { IRON_CLAIMS_NEVER, IRON_CLAIMS_MEET, IRON_CLAIMS_NOT_TOLD } Iron_ClaimsMeet;

/* Adds the places that `of` is calculated from to `places` (stb_ds), each once;
 * false when it is not told what it is calculated from. */
bool iron_turn_term_places(const Iron_TurnTermOf *terms, uint64_t of, uint64_t **places);

/* Is there a value for each place with which all of the claims are right? Each of
 * them is about something that iron_turn_term_places knows. NEVER is proved: every
 * value that a place could have was tried. `left`: how many more may be tried. */
Iron_ClaimsMeet iron_turn_claims_meet(const Iron_TurnTermOf *terms, const Iron_TurnClaim *claims, int count,
                                      const Iron_TurnPinned *pinned, int pinned_count, long long *left);

/* Is the place only divided there, `t % 9`? What the rest is says nothing of another
 * place that is no less than it. */
bool iron_turn_term_only_rest(const Iron_TurnTermOf *terms, uint64_t of, uint64_t place);

#endif /* IRON_BORROW_TURN_ANSWERS_H */
