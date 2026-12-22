"""Deterministic intent/slot parser mock with bounded, explicit outcomes."""
import json
from pathlib import Path
import uuid
import r2r
from r2r import R2RPrimitiveBase


@r2r.primitive(name='R2R.Example.ReceptionIntent', version='0.1.0', author='R2R', spec={
    "summary": "把来访者表达归一化为受约束的接待意图和槽位",
    "args": [{"name": "report_path", "type": "string", "default": ""}],
    "request_schema": {
        "type": "object",
        "additionalProperties": False,
        "required": [],
        "properties": {
            "phase": {"type": "string"},
            "attempt": {"type": "integer", "minimum": 1},
            "transcript": {"type": "string"},
            "visitor_id": {"type": "string"},
        },
    },
    "inputs": [],
    "outputs": [],
    "waits": [],
    "emits": [],
    "result_channels": [
        {"name": "phase", "type": "string"},
        {"name": "outcome", "type": "string"},
        {"name": "intent", "type": "string"},
        {"name": "slots", "type": "object"},
        {"name": "confidence", "type": "float"},
        {"name": "missing_slots", "type": "array"},
        {"name": "clarification_question", "type": "string"},
        {"name": "load_id", "type": "string"},
        {"name": "call_index", "type": "int"},
    ],
})
class UserPrimitive(R2RPrimitiveBase):
    def setup(self):
        self.parser = {'load_id': uuid.uuid4().hex}
        self.calls = 0
        self.visitors = {}

    def execute(self):
        return self.execute_once()

    def serve(self, request, context):
        if context.cancelled():
            return context.result(success=False, message='Intent parsing cancelled')
        self.calls += 1
        phase = request.get('phase', '')
        attempt = request.get('attempt', 1)
        text = request.get('transcript', '')
        visitor_id = request.get('visitor_id', '')
        if not isinstance(phase, str) or not isinstance(visitor_id, str):
            return context.result(success=False, message='Invalid intent request')
        if type(attempt) is not int or attempt < 1:
            attempt = 1
        if not isinstance(text, str):
            text = ''
        if phase == 'purpose_summary':
            purpose = self.visitors.get(visitor_id, {}).get('purpose')
            outcome, intent, slots, confidence, missing, question = (
                ('understood', purpose, {'purpose': purpose}, 1.0, [], '')
                if purpose else ('needs_staff', 'unknown', {}, 0.0,
                                 ['purpose'], '来意尚未确认。'))
        else:
            normalized = text.casefold().strip()
            outcome, intent, slots, confidence, missing, question = self._parse(
                phase, normalized, attempt)
            if phase == 'purpose' and outcome == 'understood':
                self.visitors.setdefault(visitor_id, {})['purpose'] = intent
        result = {
            'phase': phase,
            'outcome': outcome,
            'intent': intent,
            'slots': slots,
            'confidence': confidence,
            'missing_slots': missing,
            'clarification_question': question,
            'load_id': self.parser['load_id'],
            'call_index': self.calls,
        }
        self._record(dict(result, visitor_id=visitor_id,
                          request_id=context.request_id))
        return result

    @staticmethod
    def _parse(phase, text, attempt):
        if phase == 'purpose':
            if not text or text in {'...', '不知道', '不清楚', 'unclear'}:
                if attempt > 1:
                    return ('needs_staff', 'unknown', {}, 0.1,
                            ['purpose'], '来意仍不明确，请联系前台工作人员。')
                return ('needs_clarification', 'unknown', {'purpose': text}, 0.2,
                        ['purpose'], '请问您今天主要想了解什么？')
            purpose = 'exhibition_tour' if any(token in text for token in
                ('参观', '展厅', '展览', 'tour', 'exhibition')) else 'other_visit'
            return ('understood', purpose, {'purpose': text}, 0.92, [], '')

        if phase == 'drink':
            if any(token in text for token in ('咖啡', 'coffee')):
                return ('coffee', 'request_drink', {'drink': 'coffee'}, 0.96, [], '')
            if any(token in text for token in ('饮料', '水', '果汁', 'beverage', 'water', 'juice')):
                return ('beverage', 'request_drink', {'drink': 'beverage'}, 0.92, [], '')
            if any(token in text for token in
                   ('不需要', '不用', '不喝', '不要', 'none', 'no drink')):
                return ('none', 'decline_drink', {'drink': 'none'}, 0.95, [], '')
            if not text or text in {'...', '不知道', '不清楚', 'unclear'}:
                if attempt > 1:
                    return ('needs_staff', 'unknown', {}, 0.1,
                            ['drink'], '饮品选择仍不明确，请联系前台工作人员。')
                return ('needs_clarification', 'unknown', {}, 0.15,
                        ['drink'], '您想喝咖啡、现成饮料，还是不需要饮品？')
            if attempt > 1:
                return ('needs_staff', 'unknown', {'raw_drink': text}, 0.35,
                        ['drink'], '饮品选择无法安全归类，请联系前台工作人员。')
            return ('needs_clarification', 'unknown', {'raw_drink': text}, 0.45,
                    ['drink'], '我没有听清饮品选择，请再说一次。')

        return ('needs_staff', 'unsupported_request', {}, 0.0,
                ['phase'], '当前无法处理这个请求，请联系前台工作人员。')

    def _record(self, record):
        path = self.params.get('report_path', '')
        if path:
            target = Path(path)
            target.parent.mkdir(parents=True, exist_ok=True)
            with target.open('a') as stream:
                stream.write(json.dumps(record, ensure_ascii=False) + '\n')

    def teardown(self):
        self.parser = None
        self.visitors.clear()
