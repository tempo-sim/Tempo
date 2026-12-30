# Copyright Tempo Simulation, LLC. All Rights Reserved

"""The client half of the shared-memory transport for streams with large ``bytes`` fields.

A generated stream wrapper whose response type has a top-level ``bytes`` field opens its call through
``stream``. That asks the server for shared memory. A server on this machine that can offer it names
the stream's first segment in the call's initial metadata, and once this client has mapped it, moves
each large ``bytes`` field into a ring in shared memory and sends a fixed-size reference in its place.
``stream`` puts the payload back before the caller sees the message, so a caller gets the same messages
either way. The layout is documented in TempoCore's
``TempoSharedMemory.h``.

``TEMPO_SHARED_MEMORY=0`` turns it off. If the announced segment cannot be mapped (a client in a
container without the sim's ``/dev/shm``, say), the server goes on sending every payload inline, and no
later stream from that server asks again in this process.
"""

import mmap
import os
import struct
import sys
import warnings
from typing import AsyncIterator, Callable, Dict, Optional, Sequence, Tuple

from ._tempo_context import tempo_context

try:
    import _posixshmem
except ImportError:  # Windows, or a Python built without it.
    _posixshmem = None

METADATA = (("tempo-shm", "1"),)

_REF_SIZE = 80
_REF_MAGIC = b"TEMPOREF"
_SEGMENT_MAGIC = b"TEMPOSHM"
_VERSION = 1
_HEADER_SIZE = 128
_SLOT_ENTRY_SIZE = 16
_ATTACHED_OFFSET = 24
_REF = struct.Struct("<8sIIQQQQ")
_SLOT = struct.Struct("<I4xQ")
_STATE = struct.Struct("<I")
# Where a segment's header names the larger one that is to replace it.
_NEXT_OFFSET = 40
_NEXT = struct.Struct("<I4xQ32s")
_NEXT_ANNOUNCED = 1
_NEXT_REFUSED = 2

# The servers, by gRPC target, whose shared memory this process could not map, and why.
_unavailable: Dict[str, str] = {}


class Unavailable(Exception):
    """A segment the server named could not be mapped."""


def enabled(server: str) -> bool:
    """Whether new streams from the server at this gRPC target ask for shared memory."""
    if os.environ.get("TEMPO_SHARED_MEMORY", "1") == "0" or server in _unavailable:
        return False
    return sys.platform == "win32" or _posixshmem is not None or os.path.isdir("/dev/shm")


def _open_segment(name: str, size: int) -> mmap.mmap:
    if sys.platform == "win32":
        # A named file mapping. mmap makes a new, empty one if the name is not there, which the caller's
        # check of the segment's magic number refuses.
        try:
            return mmap.mmap(-1, size, tagname=name)
        except (OSError, ValueError) as e:
            raise Unavailable(f"could not map shared-memory segment {name}: {e}") from e
    try:
        if _posixshmem is not None:
            fd = _posixshmem.shm_open(name, os.O_RDWR, mode=0o600)
        else:
            fd = os.open("/dev/shm" + name, os.O_RDWR)
    except OSError as e:
        raise Unavailable(f"could not open shared-memory segment {name}: {e}") from e
    try:
        return mmap.mmap(fd, size)
    except (OSError, ValueError) as e:
        raise Unavailable(f"could not map shared-memory segment {name}: {e}") from e
    finally:
        os.close(fd)


class Reader:
    """Puts one stream's shared-memory payloads back into its messages.

    fields names the messages' bytes fields the server may move, which the generator lists
    (gen_common.shared_memory_fields); server is the gRPC target the stream comes from.
    """

    def __init__(self, fields: Sequence[str], server: str = ""):
        self._fields = tuple(fields)
        self._server = server
        # By name, oldest first. More than one only while messages sent before a move to a larger segment
        # may still be on their way.
        self._segments: Dict[str, mmap.mmap] = {}

    def _attach_segment(self, name: str, size: int):
        """Maps a segment and tells the server so."""
        segment = _open_segment(name, size)
        if segment[:8] != _SEGMENT_MAGIC or _STATE.unpack_from(segment, 8)[0] != _VERSION:
            segment.close()
            raise Unavailable(f"shared-memory segment {name} has a layout this client does not know")
        self._segments[name] = segment
        _STATE.pack_into(segment, _ATTACHED_OFFSET, 1)

    def attach(self, initial_metadata) -> bool:
        """Maps the segment the server announced in the call's initial metadata, if it announced one.

        Returns whether this client can now receive payloads through shared memory. Until it has mapped
        the announced segment, the server sends them inline.
        """
        announced = {key: value for key, value in (initial_metadata or ())}
        name = announced.get("tempo-shm-segment")
        if not name:
            return False
        try:
            self._attach_segment(name, int(announced.get("tempo-shm-size", "0")))
        except (Unavailable, ValueError) as e:
            _unavailable[self._server] = str(e)
            warnings.warn(f"Tempo shared memory is unavailable ({e}); payloads arrive inline.",
                          RuntimeWarning, stacklevel=3)
            return False
        return True

    def _attach_next(self):
        """Maps the larger segment the newest one names, if it names one.

        The server uses it only once this has marked it attached, and goes on sending what doesn't fit the
        current segment inline if it can't be mapped.
        """
        if not self._segments:
            return
        newest = next(reversed(self._segments.values()))
        state, size, name = _NEXT.unpack_from(newest, _NEXT_OFFSET)
        if state != _NEXT_ANNOUNCED:
            return
        try:
            self._attach_segment(name.rstrip(b"\0").decode("ascii"), size)
        except Unavailable as e:
            _STATE.pack_into(newest, _NEXT_OFFSET, _NEXT_REFUSED)
            warnings.warn(f"Tempo could not map a larger shared-memory segment ({e}); payloads that need it "
                          "arrive inline.", RuntimeWarning, stacklevel=4)

    def _segment(self, name: str) -> mmap.mmap:
        if name not in self._segments:
            raise RuntimeError(f"a message refers to shared-memory segment {name}, which this client has not mapped")
        # The server moves to a new segment only after its last message in the old one, so the older ones
        # are done with.
        for older in list(self._segments):
            if older == name:
                break
            self._segments.pop(older).close()
        return self._segments[name]

    def restore(self, message):
        """Replaces each reference in message with the payload it names, and frees its slot."""
        released = None
        for name in self._fields:
            value = getattr(message, name)
            if len(value) != _REF_SIZE or not value.startswith(_REF_MAGIC):
                continue
            _, version, slot, sequence, offset, length, _ = _REF.unpack_from(value)
            if version != _VERSION:
                raise RuntimeError(f"a shared-memory reference has version {version}; this client knows {_VERSION}")
            segment = self._segment(value[48:].rstrip(b"\0").decode("ascii"))
            entry = _HEADER_SIZE + slot * _SLOT_ENTRY_SIZE
            state, slot_sequence = _SLOT.unpack_from(segment, entry)
            if state != 1 or slot_sequence != sequence:
                raise RuntimeError(f"shared-memory slot {slot} holds message {slot_sequence} (state {state}), "
                                   f"not {sequence}")
            setattr(message, name, segment[offset:offset + length])
            released = (segment, entry)
        if released is not None:
            _STATE.pack_into(released[0], released[1], 0)
        self._attach_next()
        return message

    def close(self):
        for segment in self._segments.values():
            segment.close()
        self._segments.clear()


OpenCall = Callable[[Optional[Sequence[Tuple[str, str]]]], object]


async def stream(open_call: OpenCall, fields: Sequence[str]) -> AsyncIterator:
    """Yields the responses of the call open_call(metadata) opens, with their payloads in place.

    open_call takes the request metadata to send, or None; fields is as Reader takes it. The call is cancelled however this ends.
    """
    server = tempo_context().target
    reader = Reader(fields, server) if enabled(server) else None
    call = open_call(METADATA if reader is not None else None)
    try:
        if reader is not None:
            reader.attach(await call.initial_metadata())
        async for response in call:
            if reader is not None:
                reader.restore(response)
            yield response
    finally:
        call.cancel()
        if reader is not None:
            reader.close()
