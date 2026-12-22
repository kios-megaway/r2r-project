"""Bounded SSE decoding and incremental extraction of a question's public text."""
import codecs
import json


class QuestionText:
    """Parse JSON prefixes without treating strings in other fields as public speech."""
    def __init__(self):
        self.raw = ''
        self.text = ''

    def feed(self, chunk):
        self.raw += chunk
        if len(self.raw.encode('utf-8')) > 60000:
            raise ValueError('model draft exceeds stream budget')
        decoder = json.JSONDecoder()
        found = {}
        raw = self.raw

        def string(at):
            end = at + 1
            escaped = False
            while end < len(raw):
                char = raw[end]
                if char == '"' and not escaped:
                    return json.loads(raw[at:end+1]), end+1, True
                if char == '\\' and not escaped:
                    escaped = True
                else:
                    escaped = False
                end += 1
            # Decode only a complete escaped prefix. Never emit half a surrogate pair.
            for stop in range(len(raw), at, -1):
                try:
                    text = json.loads(raw[at:stop]+'"')
                    if any(0xD800 <= ord(c) <= 0xDFFF for c in text):
                        continue
                    return text, len(raw), False
                except (ValueError, UnicodeError):
                    continue
            return '', len(raw), False

        def value(at, path):
            while at < len(raw) and raw[at].isspace(): at += 1
            if at >= len(raw): return at, False
            if raw[at] == '"':
                text, end, complete = string(at)
                if path in (('interaction','kind'),('interaction','text')):
                    found[path] = text
                return end, complete
            if raw[at] in '{[':
                obj = raw[at] == '{'; close = '}' if obj else ']'; at += 1
                while at < len(raw):
                    while at < len(raw) and (raw[at].isspace() or raw[at] == ','): at += 1
                    if at >= len(raw): return at, False
                    if raw[at] == close: return at+1, True
                    key = None
                    if obj:
                        if raw[at] != '"': return at, False
                        key, at, complete = string(at)
                        if not complete: return at, False
                        while at < len(raw) and raw[at].isspace(): at += 1
                        if at >= len(raw) or raw[at] != ':': return at, False
                        at += 1
                    at, complete = value(at, path+(key,))
                    if not complete: return at, False
                return at, False
            try:
                _, end = decoder.raw_decode(raw, at)
                return end, True
            except ValueError:
                return at, False

        value(0, ())
        text = found.get(('interaction','text'), '') if found.get(('interaction','kind')) in ('question','answer') else ''
        if not text.startswith(self.text):
            raise ValueError('public model text changed within stream')
        delta = text[len(self.text):]
        self.text = text
        return delta


def read_completion(reply, deadline, clock, max_bytes, on_text=None, cancelled=None):
    """Read one OpenAI-compatible SSE response; never expose reasoning or tool arguments."""
    utf8 = codecs.getincrementaldecoder('utf-8')('strict')
    buffer = ''; data = []; content = ''; finish = None; done = False; size = 0
    public = QuestionText()
    while clock() < deadline:
        if cancelled and cancelled(): raise ValueError('model stream cancelled')
        chunk = reply.read1(4096)
        if not chunk: break
        size += len(chunk)
        if size > max_bytes: raise ValueError('model stream exceeds response budget')
        buffer += utf8.decode(chunk)
        while '\n' in buffer:
            line, buffer = buffer.split('\n', 1)
            line = line.rstrip('\r')
            if line.startswith('data:'):
                data.append(line[5:].lstrip(' '))
            elif not line and data:
                payload = '\n'.join(data); data = []
                if payload == '[DONE]': done = True; break
                item = json.loads(payload)
                choices = item.get('choices', [])
                if not choices: continue
                if len(choices) != 1 or choices[0].get('index',0) != 0:
                    raise ValueError('one streamed choice required')
                choice = choices[0]; delta = choice.get('delta', {})
                if delta.get('tool_calls') or delta.get('function_call'):
                    raise ValueError('provider tool calls are not execution authorization')
                piece = delta.get('content') or ''
                if not isinstance(piece,str): raise ValueError('model content must be text')
                content += piece
                if piece:
                    text = public.feed(piece)
                    if text and on_text: on_text(text)
                if choice.get('finish_reason') is not None: finish = choice['finish_reason']
        if done: break
    if clock() >= deadline: raise ValueError('model response deadline exceeded')
    if not done or finish != 'stop': raise ValueError('incomplete model stream')
    return content
