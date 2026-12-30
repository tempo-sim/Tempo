# Copyright Tempo Simulation, LLC. All Rights Reserved

"""The rules the Python, Rust and C++ RPC generators share (gen_common.py), on messages built here.

Needs no sim and no wheel. Run with Scripts/TestPythonAPI.sh codegen.
"""

import os
import sys

import pytest
from google.protobuf import descriptor_pb2, descriptor_pool

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "TempoCore", "Content", "Python"))

import gen_common  # noqa: E402

pytestmark = pytest.mark.codegen

F = descriptor_pb2.FieldDescriptorProto


@pytest.fixture(scope="module")
def file_descriptor():
    proto = descriptor_pb2.FileDescriptorProto(name="shared_memory_rule.proto", package="Rule", syntax="proto3")
    proto.message_type.add(name="Inner").field.add(name="nested", number=1, type=F.TYPE_BYTES, label=F.LABEL_OPTIONAL)
    message = proto.message_type.add(name="Frame")
    message.oneof_decl.add(name="choice")
    message.oneof_decl.add(name="_maybe")
    for number, (name, kind, options) in enumerate([
            ("width", F.TYPE_UINT32, {}),
            ("data", F.TYPE_BYTES, {}),
            ("caption", F.TYPE_STRING, {}),
            ("tiles", F.TYPE_BYTES, {"label": F.LABEL_REPEATED}),
            ("inner", F.TYPE_MESSAGE, {"type_name": ".Rule.Inner"}),
            ("chosen", F.TYPE_BYTES, {"oneof_index": 0}),
            ("maybe", F.TYPE_BYTES, {"oneof_index": 1, "proto3_optional": True}),
            ("depths", F.TYPE_BYTES, {})], start=1):
        message.field.add(name=name, number=number, type=kind, **{"label": F.LABEL_OPTIONAL, **options})
    service = proto.service.add(name="Frames")
    for name, streaming in (("StreamFrames", True), ("GetFrame", False)):
        service.method.add(name=name, input_type=".Rule.Inner", output_type=".Rule.Frame", server_streaming=streaming)
    pool = descriptor_pool.DescriptorPool()
    pool.Add(proto) if hasattr(pool, "Add") else pool.AddSerializedFile(proto.SerializeToString())
    return pool.FindFileByName(proto.name)


def test_only_a_streams_plain_bytes_fields_may_move_to_shared_memory(file_descriptor):
    """The rule TempoSharedMemory.cpp's IsSingularBytes applies. A field listed here that the server never
    moves costs nothing; one it moves that isn't listed reaches the caller as an 80-byte reference."""
    message = gen_common.gather_messages("Rule", file_descriptor)["Rule.Frame"]
    stream, unary = gen_common.gather_services("Rule", file_descriptor)["Rule.Frames"].rpcs
    assert gen_common.shared_memory_fields(stream, message) == ["data", "depths"]
    assert gen_common.shared_memory_fields(unary, message) == []
