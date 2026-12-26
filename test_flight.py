import tempfile
import unittest
from concurrent.futures import Future
from pathlib import Path

from flight import BATCH, Planner, encode, key, saved_chunks


REGION = Path(__file__).resolve().parent / 'build/region/r.-1.0.mca'


class FlightTest(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.cache = Path(directory.name)
        self.planner = Planner(self.cache)

    def test_saved_chunks_follow_the_pin_record(self):
        overworld = self.cache / 'world/dimensions/minecraft/overworld'
        self.assertEqual(saved_chunks(self.cache), overworld / 'region')
        pin = self.cache / 'world/storage/pin.txt'
        pin.parent.mkdir(parents=True)
        pin.write_text('calcite storage pin\nformat=1\nprovider=aragonite\n')
        self.assertEqual(saved_chunks(self.cache), overworld / 'storage/aragonite')
        pin.write_text('calcite storage pin\nformat=1\nprovider=other\n')
        with self.assertRaises(SystemExit):
            saved_chunks(self.cache)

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

    def test_section_needs_both_files(self):
        voxy = self.cache / 'voxy'
        voxy.mkdir()
        both, one = key(1, 1), key(2, 2)
        for path in (self.cache / f'{both:016x}', voxy / f'{both:016x}', self.cache / f'{one:016x}'):
            path.touch()
        p = Planner(self.cache)
        self.assertEqual(p.known, {both})
        (self.cache / f'{key(0, 0):016x}').touch()
        self.assertIn(key(0, 0), p.take(0, [(0, 0)]))

    @unittest.skipUnless(REGION.exists(), 'node test.mjs --bake writes the region')
    def test_encode_links_both_files(self):
        x, z = -1, 1
        name = f'{key(x, z):016x}'
        self.assertTrue(encode(REGION.parent, self.cache, x, z))
        self.assertEqual([f.name for f in self.cache.iterdir()], [name])
        before = (self.cache / name).stat().st_ino
        (self.cache / 'voxy').mkdir()
        self.assertTrue(encode(REGION.parent, self.cache, x, z))
        self.assertGreater((self.cache / 'voxy' / name).stat().st_size, 80)
        self.assertEqual((self.cache / name).stat().st_ino, before)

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
