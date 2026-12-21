import tempfile
import unittest
from concurrent.futures import Future
from pathlib import Path

from flight import BATCH, Planner, key


class FlightTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.cache = Path(directory.name)
        self.planner = Planner(self.cache)

    def test_direction_and_turn(self):
        p = self.planner
        p.move([(0, 0)], 64)
        p.move([(64, 0)], 64)
        scores = {pos: score for score, pos in p.todo}
        self.assertLess(scores[(-1, 0)], scores[(10, 0)])
        self.assertLess(scores[(10, 0)], scores[(-8, 0)])
        p.move([(0, 0)], 64)
        scores = {pos: score for score, pos in p.todo}
        self.assertLess(scores[(-9, 0)], scores[(9, 0)])
        p.move([(8192, 0)], 64)
        self.assertTrue(all(x >= 112 for _, (x, z) in p.todo))

    def test_window_crosses_section_center(self):
        self.planner.move([(-33, 0)], 4)
        self.assertNotIn((0, 0), dict((pos, score) for score, pos in self.planner.todo))
        self.planner.move([(-31, 0)], 4)
        self.assertIn((0, 0), [pos for score, pos in self.planner.todo])

    def test_requests_and_cache(self):
        p = self.planner
        p.move([(0, 0), (0, 0)], 64)
        (self.cache / f'{key(-1, 0):016x}').touch()
        batch = p.take(0, [(-1, 0), (-9, 3), (-9, 3)])
        self.assertEqual(len(set(batch)), BATCH)
        self.assertNotIn(key(-1, 0), batch)
        self.assertEqual(batch[0], key(-9, 3))
        self.assertFalse(set(batch).intersection(p.take(0)))
        ready = Future()
        ready.set_result(True)
        p.advance(1, lambda x, z: ready)
        p.advance(2, lambda x, z: ready)
        self.assertFalse(p.pending)
        self.assertTrue(set(batch).issubset(p.known))

    def test_unsaved(self):
        p = self.planner
        p.move([(0, 0)], 4)
        batch = p.take(0)
        missing = Future()
        missing.set_result(False)
        p.advance(1, lambda x, z: missing)
        p.advance(4, lambda x, z: missing)
        self.assertFalse(p.take(5, [(0, 0)]))
        self.assertEqual(p.take(7, [(0, 0)]), [key(0, 0)])
        self.assertIn(key(0, 0), batch)


if __name__ == '__main__':
    unittest.main()
