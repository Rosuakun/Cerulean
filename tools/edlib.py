"""Byte-exact edits for files with mixed CRLF / LF line ends.

sub(b, old, new): `old` matches with each newline as \r?\n. `new` must contain `old` (an insertion around it) or
be a fresh replacement; when it contains it, the matched bytes are kept as they are (their line ends included) and
only the inserted text is new (LF line ends, or CRLF if the matched text's first line end is CRLF).
"""
import re


def sub(b, old, new, count=1):
    pat = re.compile(b'\r?\n'.join(re.escape(x) for x in old.encode().split(b'\n')))
    ms = list(pat.finditer(b))
    assert len(ms) == count, (old[:80], len(ms))
    m = ms[0]
    matched = m.group(0)
    eol = b'\r\n' if b'\r\n' in matched else b'\n'
    ob, nb = old.encode(), new.encode()
    if ob in nb:
        pre, post = nb.split(ob, 1)
        out = pre.replace(b'\n', eol) + matched + post.replace(b'\n', eol)
    else:
        out = nb.replace(b'\n', eol)
    return b[:m.start()] + out + b[m.end():]
