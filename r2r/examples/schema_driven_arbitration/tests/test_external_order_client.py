import contextlib
import io
import unittest
from external_order import submit_order


class ClientStub:
    def __init__(self, pages):
        self.pages = iter(pages)
        self.reads = []
        self.writes = []

    def read(self, port, *, after=0):
        self.reads.append((port, after))
        return next(self.pages)

    def write(self, port, data, **options):
        self.writes.append((port, data, options))
        return {"accepted": True, "message_id": options["message_id"]}


class ExternalOrderClientTests(unittest.TestCase):
    def test_standard_message_and_new_output_cursor(self):
        result = {"receipt": {"beverage": "coffee", "quantity": 1}}
        client = ClientStub([
            {"messages": [{"sequence": 9, "data": {"receipt": {"beverage": "water"}}}], "next_cursor": 9},
            {"messages": [{"sequence": 10, "data": result}], "next_cursor": 10, "truncated": False},
        ])
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(submit_order(client, "coffee", message_id="order-001"), result)
        self.assertEqual(client.reads, [("order_receipts", 0), ("order_receipts", 9)])
        self.assertEqual(client.writes, [("drink_orders", {"data": "coffee"},
                                         {"type": "std_msgs/msg/String", "message_id": "order-001"})])

    def test_cache_gap_is_not_reported_as_business_success(self):
        client = ClientStub([
            {"messages": [], "next_cursor": 0},
            {"messages": [], "next_cursor": 20, "truncated": True},
        ])
        with contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaisesRegex(RuntimeError, "输出缓存发生覆盖"):
                submit_order(client, "coffee", message_id="order-002")

    def test_timeout_does_not_retry_unknown_order(self):
        client = ClientStub([{"messages": [], "next_cursor": 0}])
        with contextlib.redirect_stdout(io.StringIO()):
            with self.assertRaises(TimeoutError):
                submit_order(client, "coffee", message_id="order-003", timeout=0)
        self.assertEqual(len(client.writes), 1)


if __name__ == "__main__":
    unittest.main(verbosity=2)
