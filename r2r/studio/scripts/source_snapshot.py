"""Read-only Python highlighting via the standard tokenizer; never import primitives."""
import io
import keyword
import tokenize


def highlight(source):
    lines = source.splitlines(keepends=True)
    offsets = [0]
    for line in lines:
        offsets.append(offsets[-1] + len(line))

    def offset(position):
        row, column = position
        return offsets[min(row - 1, len(offsets) - 1)] + column

    segments = []
    cursor = 0
    previous = ''
    try:
        for token in tokenize.generate_tokens(io.StringIO(source).readline):
            kind = ''
            if token.type == tokenize.COMMENT:
                kind = 'comment'
            elif token.type == tokenize.STRING:
                kind = 'string'
            elif token.type == tokenize.NUMBER:
                kind = 'number'
            elif token.type == tokenize.NAME:
                if keyword.iskeyword(token.string):
                    kind = 'keyword'
                elif previous in ('def', 'class'):
                    kind = 'definition'
                elif token.string in ('self', 'cls'):
                    kind = 'self'
            elif token.type == tokenize.OP:
                kind = 'operator'
            if token.type not in (tokenize.INDENT, tokenize.DEDENT, tokenize.NL, tokenize.NEWLINE):
                previous = token.string
            if not kind:
                continue
            start, end = offset(token.start), offset(token.end)
            if start > cursor:
                segments.append({'kind': 'plain', 'text': source[cursor:start]})
            segments.append({'kind': kind, 'text': source[start:end]})
            cursor = end
    except (tokenize.TokenError, IndentationError, SyntaxError):
        return [{'kind': 'plain', 'text': source}], '无法完整分词，已保留原文。'
    if cursor < len(source):
        segments.append({'kind': 'plain', 'text': source[cursor:]})
    return segments, ''
