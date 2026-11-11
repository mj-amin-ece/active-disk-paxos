# Type stubs for geni.portal -- the parameter-binding + RSpec-emission API
# CloudLab profiles use. See cloudlab/profile.py for usage.

from __future__ import annotations

from collections.abc import Iterable
from typing import Any

class ParameterType:
    INTEGER: str
    BOOLEAN: str
    STRING: str
    FLOAT: str
    NODETYPE: str
    NAMESPACE: str
    LATITUDE: str
    LONGITUDE: str

class ParameterError(Exception):
    def __init__(self, message: str, fields: list[str] = ...) -> None: ...

class Context:
    def defineParameter(
        self,
        name: str,
        label: str,
        type: str,
        default: Any = ...,
        legalValues: Iterable[tuple[Any, str]] | None = ...,
        longDescription: str = ...,
        advanced: bool = ...,
        groupId: str | None = ...,
    ) -> None: ...
    def bindParameters(self) -> Any: ...
    def verifyParameters(self) -> None: ...
    def reportError(self, err: ParameterError) -> None: ...
    def reportWarning(self, msg: str) -> None: ...
    def makeRequestRSpec(self) -> Any: ...
    def printRequestRSpec(self, rspec: Any = ...) -> None: ...
