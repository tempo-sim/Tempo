# Copyright Tempo Simulation, LLC. All Rights Reserved

"""The client half of the shared-memory transport, against a segment laid out as the server lays one out.

No sim: this writes the segment itself, from the layout documented in TempoCore's TempoSharedMemory.h.
The sensors group checks the two halves together.
"""

import mmap
import os
import struct
import sys
import uuid

import pytest

pytestmark = pytest.mark.contract

# The fake server segment is a named file mapping on Windows and POSIX shared memory elsewhere, as the server's is.
WINDOWS = sys.platform == "win32"
_posixshmem = None if WINDOWS else pytest.importorskip("_posixshmem")
NAME_PREFIX = "Local\\t.test." if WINDOWS else "/tempo.test."

from tempo_sim import _shared_memory  # noqa: E402
import tempo_sim.TempoSensors.Camera_pb2 as Camera  # noqa: E402

HEADER_SIZE = 128
DATA_OFFSET = 4096


class FakeServerSegment:
    def __init__(self, slot_count=2, slot_size=1 << 16):
        self.name = f"{NAME_PREFIX}{uuid.uuid4().hex[:8]}"
        self.slot_count = slot_count
        self.slot_size = slot_size
        self.size = DATA_OFFSET + slot_count * slot_size
        if WINDOWS:
            self.map = mmap.mmap(-1, self.size, tagname=self.name)
        else:
            fd = _posixshmem.shm_open(self.name, os.O_CREAT | os.O_EXCL | os.O_RDWR, mode=0o600)
            try:
                os.ftruncate(fd, self.size)
                self.map = mmap.mmap(fd, self.size)
            finally:
                os.close(fd)
        struct.pack_into("<8sIIQII Q", self.map, 0, b"TEMPOSHM", 1, slot_count, slot_size, 0, 0, DATA_OFFSET)

    def write(self, slot, sequence, payload):
        offset = DATA_OFFSET + slot * self.slot_size
        self.map[offset:offset + len(payload)] = payload
        struct.pack_into("<Q", self.map, HEADER_SIZE + slot * 16 + 8, sequence)
        struct.pack_into("<I", self.map, HEADER_SIZE + slot * 16, 1)
        name = self.name.encode().ljust(32, b"\0")
        return struct.pack("<8sIIQQQQ", b"TEMPOREF", 1, slot, sequence, offset, len(payload), self.size) + name

    def announce_next(self, name, size):
        """Names the segment that is to replace this one."""
        struct.pack_into("<I4xQ32s", self.map, 40, 1, size, name.encode())

    def next_state(self):
        return struct.unpack_from("<I", self.map, 40)[0]

    def metadata(self):
        return (("tempo-shm-segment", self.name), ("tempo-shm-size", str(self.size)))

    def slot_state(self, slot):
        return struct.unpack_from("<I", self.map, HEADER_SIZE + slot * 16)[0]

    def attached(self):
        return struct.unpack_from("<I", self.map, 24)[0]

    def close(self):
        self.map.close()
        if WINDOWS:
            return  # The name goes with the last handle to it.
        try:
            _posixshmem.shm_unlink(self.name)
        except FileNotFoundError:
            pass


@pytest.fixture(autouse=True)
def forget_failures(monkeypatch):
    monkeypatch.setattr(_shared_memory, "_unavailable", {})


@pytest.fixture
def segment():
    s = FakeServerSegment()
    yield s
    s.close()


def test_reference_is_replaced_by_its_payload_and_frees_its_slot(segment):
    payload = os.urandom(100_000 % segment.slot_size)
    image = Camera.ColorImage(width_px=4, height_px=4, data=segment.write(1, 7, payload))
    assert len(image.data) == 80

    reader = _shared_memory.Reader(["data"], "test")
    try:
        assert reader.attach(segment.metadata())
        reader.restore(image)
    finally:
        reader.close()

    assert image.data == payload
    assert image.width_px == 4
    assert segment.slot_state(1) == 0, "the slot was not freed"
    assert segment.attached() == 1, "the client did not mark the segment attached"


def test_inline_payload_is_left_alone(segment):
    payload = b"\x01" * 80  # A reference's length, but not a reference.
    image = Camera.ColorImage(data=payload)
    reader = _shared_memory.Reader(["data"], "test")
    reader.restore(image)
    reader.close()
    assert image.data == payload


def test_stale_slot_is_an_error(segment):
    reference = segment.write(0, 3, b"x" * 1000)
    struct.pack_into("<Q", segment.map, HEADER_SIZE + 8, 4)  # The slot moved on to another message.
    reader = _shared_memory.Reader(["data"], "test")
    try:
        assert reader.attach(segment.metadata())
        with pytest.raises(RuntimeError, match="holds message 4"):
            reader.restore(Camera.ColorImage(data=reference))
    finally:
        reader.close()


def test_a_reference_into_a_segment_never_attached_is_an_error(segment):
    reader = _shared_memory.Reader(["data"], "test")
    with pytest.raises(RuntimeError, match="not mapped"):
        reader.restore(Camera.ColorImage(data=segment.write(0, 1, b"x" * 1000)))


def test_a_larger_segment_is_attached_while_the_old_one_is_still_read(segment):
    larger = FakeServerSegment(slot_size=1 << 17)
    reader = _shared_memory.Reader(["data"], "test")
    try:
        assert reader.attach(segment.metadata())
        # Two messages on their way in the old segment when the new one is announced.
        images = [Camera.ColorImage(data=segment.write(slot, slot + 1, bytes([slot]) * 1000)) for slot in (0, 1)]
        segment.announce_next(larger.name, larger.size)
        for slot, image in enumerate(images):
            assert reader.restore(image).data == bytes([slot]) * 1000
            assert larger.attached() == 1
        moved = Camera.ColorImage(data=larger.write(0, 3, b"z" * 100_000))
        assert reader.restore(moved).data == b"z" * 100_000
        assert list(reader._segments) == [larger.name], "the old segment is still mapped"
    finally:
        reader.close()
        larger.close()


def test_a_larger_segment_that_cannot_be_mapped_is_refused_and_the_stream_goes_on(segment):
    reader = _shared_memory.Reader(["data"], "test")
    try:
        assert reader.attach(segment.metadata())
        segment.announce_next(f"{NAME_PREFIX}missing", 8192)
        with pytest.warns(RuntimeWarning, match="larger"):
            assert reader.restore(Camera.ColorImage(data=b"inline")).data == b"inline"
        assert segment.next_state() == 2, "the server was not told"
        assert reader.restore(Camera.ColorImage(data=segment.write(0, 1, b"y" * 1000))).data == b"y" * 1000
    finally:
        reader.close()
    assert _shared_memory.enabled("test"), "later streams can still use shared memory"


def test_attach_maps_the_announced_segment(segment):
    reader = _shared_memory.Reader(["data"], "test")
    try:
        assert reader.attach(segment.metadata())
    finally:
        reader.close()
    assert segment.attached() == 1


def test_attach_without_an_announcement_does_nothing():
    reader = _shared_memory.Reader(["data"], "test")
    assert not reader.attach((("content-type", "application/grpc"),))
    assert not reader.attach(None)


def test_a_segment_that_cannot_be_mapped_leaves_payloads_inline_from_that_server_alone():
    reader = _shared_memory.Reader(["data"], "contained:1")
    with pytest.warns(RuntimeWarning):
        assert not reader.attach((("tempo-shm-segment", f"{NAME_PREFIX}missing"), ("tempo-shm-size", "8192")))
    assert not _shared_memory.enabled("contained:1"), "a later stream would ask again"
    assert _shared_memory.enabled("local:2")
