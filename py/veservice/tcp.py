"""Vein envelope framing for the C++ line-JSON and binary TCP servers."""

import asyncio
import json
import struct
from urllib.parse import urlparse

from ._msgpack import mp_pack, mp_unpack


_MAX_FRAME = 64 * 1024 * 1024


class TcpChannel:
    def __init__(self, reader, writer, binary):
        self.reader = reader
        self.writer = writer
        self.binary = binary
        self._write_lock = asyncio.Lock()

    @classmethod
    async def open(cls, url: str):
        addr = urlparse(url)
        binary = addr.scheme == "msgpack"
        reader, writer = await asyncio.open_connection(
            addr.hostname, addr.port or (11000 if binary else 12200), limit=_MAX_FRAME
        )
        return cls(reader, writer, binary)

    async def send_envelope(self, message: dict) -> int:
        if self.binary:
            payload = bytearray()
            mp_pack(message, payload)
            frame = struct.pack("<BI", 0, len(payload)) + payload
        else:
            frame = (json.dumps(message, ensure_ascii=False, separators=(",", ":")) + "\n").encode()
        async with self._write_lock:
            self.writer.write(frame)
            await self.writer.drain()
        return len(frame)

    async def receive(self):
        if not self.binary:
            line = await self.reader.readline()
            if not line:
                raise EOFError
            return json.loads(line), len(line)
        header = await self.reader.readexactly(5)
        flag, size = struct.unpack("<BI", header)
        if size > _MAX_FRAME or flag & 0xC0 == 0:
            raise ValueError("Invalid binary response frame")
        payload = await self.reader.readexactly(size)
        message, end = mp_unpack(memoryview(payload), 0)
        if end != size or not isinstance(message, dict):
            raise ValueError("Invalid binary envelope")
        return message, size + 5

    async def close(self):
        self.writer.close()
        try:
            await self.writer.wait_closed()
        except OSError:
            pass
