"""Plan Overworld terrain near moving players and encode saved chunks off the server thread."""
import heapq
import math
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

BAKE = Path(__file__).resolve().parent / 'build/bake'
BATCH = 16
MIN_FREE = 12 << 30


def key(x, z):
    return 6 | ((x & 0xfffffff) << 8) | ((z & 0xfffffff) << 36)


def saved_chunks(server):
    """The folder of the Overworld's region files, whichever format the world is kept in."""
    overworld = server / 'world/dimensions/minecraft/overworld'
    try:
        pin = (server / 'world/storage/pin.txt').read_text()
    except FileNotFoundError:
        return overworld / 'region'
    provider = dict(line.split('=', 1) for line in pin.splitlines() if '=' in line).get('provider')
    if provider != 'aragonite':
        raise SystemExit(f'The world is kept by the storage plugin {provider}, whose files this cannot read')
    return overworld / 'storage/aragonite'


def folders(cache):
    """The DH folder, and the Voxy one when the server has it."""
    voxy = cache / 'voxy'
    return [cache, voxy] if voxy.is_dir() else [cache]


def encode(region, cache, x, z):
    name = f'{key(x, z):016x}'
    targets = folders(cache)
    if all((folder / name).exists() for folder in targets):
        return True
    source = region / f"r.{x >> 3}.{z >> 3}.{'arag' if region.name == 'aragonite' else 'mca'}"
    if not source.exists():
        return False
    # Link only complete sections. A concurrent live write takes precedence.
    with tempfile.TemporaryDirectory(dir=cache.parent) as stage:
        stages = [Path(stage) / folder.relative_to(cache) for folder in targets]
        for folder in stages[1:]:
            folder.mkdir()
        result = subprocess.run([BAKE, stage, source, str(x), str(z)])
        if result.returncode:
            return False
        for folder, target in zip(stages, targets):
            try:
                os.link(folder / name, target / name)
            except FileExistsError:
                pass
    return True


def priority(x, z, dx, dz):
    distance = max(abs(x), abs(z))
    # Fill the nearest 32 chunks first. Beyond them, favor travel over camera yaw.
    ahead = x * dx + z * dz
    return (distance > 8, distance - (0.65 * ahead if distance > 8 else 0), -ahead, x*x + z*z)


class Planner:
    def __init__(self, cache):
        self.cache = cache
        self.known = set.intersection(*(
            {int(f.name, 16) for f in folder.iterdir()
             if len(f.name) == 16 and all(c in '0123456789abcdef' for c in f.name)}
            for folder in folders(cache)))
        self.prior = []
        self.window = None
        self.todo = []
        self.pending = {}
        self.retry = {}
        self.generated = 0

    def move(self, positions, radius):
        centers = []
        prior = []
        r = radius * 16
        for i, (x, z) in enumerate(positions):
            px, pz = x // 64, z // 64
            dx = dz = 0
            if i < len(self.prior):
                ox, oz, vx, vz = self.prior[i]
                length = math.hypot(x - ox, z - oz)
                if 0 < length < 256:
                    dx, dz = (x - ox) / length, (z - oz) / length
                elif not length:
                    dx, dz = vx, vz
            dx, dz = round(dx, 1), round(dz, 1)
            prior.append((x, z, dx, dz))
            # A section is in range when its center is within the configured radius.
            xs = range((x - r + 31) // 64, (x + r - 32) // 64 + 1)
            zs = range((z - r + 31) // 64, (z + r - 32) // 64 + 1)
            centers.append((px, pz, dx, dz, xs, zs))
        self.prior = prior
        if self.window == centers:
            return
        self.window = centers
        self.todo.clear()
        for px, pz, dx, dz, xs, zs in centers:
            for x in xs:
                for z in zs:
                    pos = (x, z)
                    if key(x, z) in self.known or pos in self.pending:
                        continue
                    self.todo.append((priority(x-px, z-pz, dx, dz), pos))
        heapq.heapify(self.todo)

    def advance(self, now, submit):
        for pos, (started, future) in list(self.pending.items()):
            if future is None:
                if now >= started + 0.8:
                    self.pending[pos] = started, submit(*pos)
            elif future.done():
                if future.result():
                    self.known.add(key(*pos))
                    self.generated += 1
                elif now < started + 3:
                    self.pending[pos] = started, submit(*pos)
                    continue
                else:
                    # Player-loaded chunks can stay unsaved. Leave them to the live reader.
                    self.retry[pos] = now
                del self.pending[pos]

    def take(self, now, wanted=()):
        result = []
        # A client can request saved terrain before the speculative pass reaches it.
        demand = iter(wanted)
        while len(result) < BATCH and len(self.pending) < 192:
            pos = next(demand, None)
            cooldown = 2
            if pos is None:
                if not self.todo:
                    break
                _, pos = heapq.heappop(self.todo)
                cooldown = 30
            code = key(*pos)
            if code in self.known or pos in self.pending:
                continue
            if pos in self.retry:
                if now - self.retry[pos] < cooldown:
                    continue
                del self.retry[pos]
            if all((folder / f'{code:016x}').exists() for folder in folders(self.cache)):
                self.known.add(code)
                continue
            self.pending[pos] = (now, None)
            result.append(code)
        if not result and not self.todo and not self.pending and self.retry:
            ready = [pos for pos, failed in self.retry.items() if now - failed >= 30]
            if ready:
                for pos in ready:
                    del self.retry[pos]
                self.window = None
        return result


def run(server):
    files = server / 'plugins/ridgeline/files'
    cache = files / 'baked'
    region = saved_chunks(server)
    cache.mkdir(parents=True, exist_ok=True)
    planner = Planner(cache)
    print(f'Loaded {len(planner.known)} sections', flush=True)
    last_report = 0
    last_counts = None
    with ThreadPoolExecutor(max_workers=8) as pool, subprocess.Popen(
            ['inotifywait', '-mq', '-e', 'moved_to', '--format', '%f', files],
            text=True, stdout=subprocess.PIPE) as events:
        try:
            for name in events.stdout:
                if name.strip() != 'flight':
                    continue
                data = (files / 'flight').read_bytes()
                if not 24 <= len(data) <= 16 + 8 * (32 + 80) or len(data) % 8:
                    continue
                stamp, radius, count = struct.unpack_from('>QII', data)
                pairs = list(struct.iter_unpack('>ii', data[16:]))
                if not 1 <= count <= min(32, len(pairs)) or not 4 <= radius <= 512 or abs(time.time()*1000 - stamp) > 1500:
                    continue
                positions, wanted = pairs[:count], pairs[count:]
                wanted.sort(key=lambda pos: min(max(abs(pos[0] - x//64), abs(pos[1] - z//64))
                                                for x, z in positions))
                now = time.monotonic()
                planner.advance(now, lambda x, z: pool.submit(encode, region, cache, x, z))
                planner.move(positions, radius)
                batch = []
                if shutil.disk_usage(cache).free > MIN_FREE:
                    batch = planner.take(now, wanted)
                    if not batch and planner.pending:
                        # Keep the short cadence while encoders drain. Zero is not a DH position.
                        batch = [0]
                tmp = files / 'route.next'
                tmp.write_bytes(struct.pack('>Q'+'Q'*len(batch), stamp, *batch))
                tmp.replace(files / 'route')
                counts = planner.generated, len(planner.pending), len(planner.todo)
                if counts != last_counts and now - last_report >= 10:
                    print('{} ready, {} pending, {} queued'.format(*counts), flush=True)
                    last_report = now
                    last_counts = counts
        finally:
            events.terminate()


if __name__ == '__main__':
    run(Path(sys.argv[1]).resolve())
