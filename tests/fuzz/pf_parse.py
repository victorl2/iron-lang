"""The model of String.to_int / to_float / to_int_or / to_float_or (manual
9.2), shared by the program fuzzers that parse text (pf_strmore,
pf_strcoll, pf_coll).

A number may have whitespace (space, tab, line feed, carriage return,
vertical tab, form feed) around it and nothing else. to_int reads an
optional sign and decimal digits; to_float reads an optional sign, digits
with an optional fraction or a fraction alone, and an optional exponent,
or one of the words the formatter writes: "inf", "-inf", "NaN" (#1820).
The result is Result.Ok(value) or Result.Err of a ParseError:

  Empty        no text, or only whitespace
  Invalid(p)   the character at position p (characters from 0, as for
               char_at) cannot be part of the number; a number that stops
               too early ("-", "1e", "1e+") has the position just past
               what was read, which is the length of the text when
               nothing follows. A dot with no digit on either side is
               itself the character reported (".", "-.").
  OutOfRange   a number the type cannot hold: an Int outside 64 bits, a
               Float past the largest Float. A float too small to tell
               from zero is 0.

The shape is checked before the range: "99999999999999999999x" is
Invalid(20), not OutOfRange. to_int_or(d) and to_float_or(d) give d for
every Err.

The probes print a result through pint / pflt (PARSE_HELPERS), whose text
show() gives for the model's value.
"""
import math

WS = ' \t\n\r\x0b\x0c'
DIGITS = '0123456789'

EMPTY = ('empty',)
RANGE = ('range',)


def _invalid(p):
    return ('invalid', p)


def _tail(s, p):
    """After the number only whitespace may follow: None, or the error."""
    while p < len(s) and s[p] in WS:
        p += 1
    return None if p == len(s) else _invalid(p)


def parse_int(s):
    """('ok', v), EMPTY, RANGE or ('invalid', position) for s.to_int()."""
    n = len(s)
    p = 0
    while p < n and s[p] in WS:
        p += 1
    if p == n:
        return EMPTY
    start = p
    if s[p] in '+-':
        p += 1
    first = p
    while p < n and s[p] in DIGITS:
        p += 1
    if p == first:
        return _invalid(p)
    bad = _tail(s, p)
    if bad:
        return bad
    v = int(s[start:p])
    if not -(1 << 63) <= v < (1 << 63):
        return RANGE
    return ('ok', v)


def parse_float(s):
    """('ok', v), EMPTY, RANGE or ('invalid', position) for s.to_float()."""
    n = len(s)
    p = 0
    while p < n and s[p] in WS:
        p += 1
    if p == n:
        return EMPTY
    start = p
    # The three words the formatter writes, in exactly its spelling (#1820).
    for word, value in (('-inf', -math.inf), ('inf', math.inf), ('NaN', math.nan)):
        if s.startswith(word, p):
            q = p + len(word)
            while q < n and s[q] in WS:
                q += 1
            return ('ok', value) if q == n else _invalid(q)
    if s[p] in '+-':
        p += 1
    first = p
    while p < n and s[p] in DIGITS:
        p += 1
    whole = p > first
    frac = False
    if p < n and s[p] == '.':
        dot = p
        p += 1
        while p < n and s[p] in DIGITS:
            p += 1
        frac = p > dot + 1
        if not whole and not frac:
            return _invalid(dot)
    if not whole and not frac:
        return _invalid(p)
    if p < n and s[p] in 'eE':
        p += 1
        if p < n and s[p] in '+-':
            p += 1
        first = p
        while p < n and s[p] in DIGITS:
            p += 1
        if p == first:
            return _invalid(p)
    bad = _tail(s, p)
    if bad:
        return bad
    v = float(s[start:p])
    if v in (float('inf'), float('-inf')):
        return RANGE
    return ('ok', v)


def value_or(res, default):
    return res[1] if res[0] == 'ok' else default


def show(res, fmt=str):
    """The text pint / pflt print for a result; fmt formats the value."""
    if res[0] == 'ok':
        return 'ok:' + fmt(res[1])
    if res[0] == 'invalid':
        return f'invalid@{res[1]}'
    return res[0]


PARSE_HELPERS = '''func perr(e: ParseError) -> String {
    match e {
        ParseError.Empty -> return "empty"
        ParseError.Invalid(at) -> return "invalid@{at}"
        ParseError.OutOfRange -> return "range"
    }
}

func pint(r: Result[Int, ParseError]) -> String {
    match r {
        Result.Ok(n) -> return "ok:{n}"
        Result.Err(e) -> return perr(e)
    }
}

func pflt(r: Result[Float, ParseError]) -> String {
    match r {
        Result.Ok(x) -> return "ok:{x}"
        Result.Err(e) -> return perr(e)
    }
}'''
