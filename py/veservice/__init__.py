"""Transport clients with no application state or command registry."""

from .client import AsyncVeClient, VeClient

__all__ = ["connect", "VeClient", "AsyncVeClient"]


async def connect(url: str, *, timeout: float = 30, http_transport=None) -> AsyncVeClient:
    return await AsyncVeClient(url, timeout=timeout, http_transport=http_transport).connect()
