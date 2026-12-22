import queue
import threading
import unittest

from r2r.stream_processing import StreamContractError, StreamProcessing, StreamStopped


class StreamProcessingTests(unittest.TestCase):
    def test_one_to_one_and_contract_violations(self):
        stream = StreamProcessing('camera', 'action', capacity=1)
        self.assertIsNone(stream.read('camera', 0))
        self.assertTrue(stream.submit('frame-1', b'image'))
        self.assertFalse(stream.submit('frame-2', b'image2'))
        self.assertEqual(stream.read('camera', 0), b'image')
        with self.assertRaises(StreamContractError):
            stream.read('camera', 0)
        with self.assertRaises(StreamContractError):
            stream.write('other', b'action')
        self.assertTrue(stream.write('action', b'action'))
        with self.assertRaises(StreamContractError):
            stream.write('action', b'again')
        self.assertEqual(stream.take_result(), {'kind': 'output', 'input_id': 'frame-1',
                                                'port': 'action', 'value': b'action'})

    def test_full_result_queue_does_not_complete_input(self):
        stream = StreamProcessing('in', 'out', capacity=1, allow_skip=True)
        stream.submit(1, 'a')
        stream.read('in', 0)
        self.assertTrue(stream.write('out', 'x'))
        stream.submit(2, 'b')
        stream.read('in', 0)
        self.assertFalse(stream.skip('filtered'))
        with self.assertRaises(StreamContractError):
            stream.read('in', 0)
        self.assertEqual(stream.take_result()['input_id'], 1)
        self.assertTrue(stream.skip('filtered'))
        self.assertEqual(stream.take_result(), {'kind': 'skip', 'input_id': 2, 'reason': 'filtered'})

    def test_close_interrupts_blocked_reader(self):
        stream = StreamProcessing('in', 'out')
        started = threading.Event()
        results = queue.Queue()
        def reader():
            started.set()
            try:
                results.put(stream.read('in', 10000))
            except Exception as error:
                results.put(error)
        thread = threading.Thread(target=reader)
        thread.start()
        self.assertTrue(started.wait(1))
        stream.close()
        thread.join(1)
        self.assertFalse(thread.is_alive())
        self.assertIsInstance(results.get_nowait(), StreamStopped)

    def test_expired_credit_and_cancelled_accepted_read(self):
        stream = StreamProcessing('in', 'out')
        stream.on_demand = True
        self.assertIsNone(stream.read('in', 0))
        old = stream.ticket
        self.assertFalse(stream.submit('late', b'x', ticket=old))

        class Cancelled(Exception):
            pass

        def accept_then_cancel():
            if stream.waiting:
                self.assertFalse(stream.submit('late', b'x', ticket=old))
                self.assertTrue(stream.submit('accepted', b'y', ticket=stream.waiting))
                raise Cancelled()

        stream.safe_point = accept_then_cancel
        with self.assertRaises(Cancelled):
            stream.read('in', 1000)
        self.assertEqual(stream.take_result()['input_id'], 'accepted')
        self.assertFalse(stream.inputs)
        self.assertIsNone(stream.active)
        self.assertEqual(stream.waiting, 0)
        stream.safe_point = None
        self.assertIsNone(stream.read('in', 0))

    def test_owner_and_close(self):
        stream = StreamProcessing('in', 'out')
        stream.read('in', 0)
        results = queue.Queue()
        def other_thread():
            try:
                stream.read('in', 0)
            except Exception as error:
                results.put(error)
        thread = threading.Thread(target=other_thread)
        thread.start()
        thread.join()
        self.assertIsInstance(results.get_nowait(), StreamContractError)
        stream.close()
        self.assertFalse(stream.submit('id', 'data'))
        with self.assertRaises(StreamStopped):
            stream.read('in', 0)

    def test_one_to_many_preserves_output_order_and_requires_completion(self):
        stream = StreamProcessing('in', 'out', processing='one_to_many')
        self.assertTrue(stream.submit('frame-a', 'input'))
        stream.read('in', 0)
        self.assertTrue(stream.write('out', {'n': 1}))
        self.assertTrue(stream.write('out', {'n': 2}))
        with self.assertRaises(StreamContractError):
            stream.read('in', 0)
        self.assertTrue(stream.complete())
        self.assertEqual(stream.take_result(), {'kind': 'batch', 'input_id': 'frame-a',
                                                'port': 'out', 'values': [{'n': 1}, {'n': 2}]})

    def test_existing_worker_stream_api_is_proxied(self):
        import r2r_worker_stream
        stream = StreamProcessing('camera', 'actions')
        context = r2r_worker_stream.get_worker_context()
        context.input_topics = {'camera': 'camera-topic'}
        context.output_topics = {'actions': 'action-topic'}
        r2r_worker_stream.set_replica_processing(stream)
        try:
            reader = r2r_worker_stream.get_input_stream('camera')
            writer = r2r_worker_stream.get_output_stream('actions')
            self.assertTrue(stream.submit('frame-1', {'pixels': b'x'}))
            self.assertEqual(reader.read(0), {'pixels': b'x'})
            self.assertTrue(writer.write({'motion': 1}))
            self.assertEqual(stream.take_result()['value'], {'motion': 1})
        finally:
            r2r_worker_stream.set_replica_processing(None)
            context.reset()


if __name__ == '__main__':
    unittest.main()
