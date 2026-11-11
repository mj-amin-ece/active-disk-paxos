# Type stubs for geni.rspec.pg -- the ProtoGENI RSpec helpers CloudLab
# profiles use. See cloudlab/profile.py for usage.

from __future__ import annotations

class Request:
    def LAN(self, name: str) -> LAN: ...
    def RawPC(self, name: str) -> RawPC: ...
    def Link(self, name: str) -> Link: ...

class IPv4Address:
    def __init__(self, address: str, netmask: str) -> None: ...

class Interface:
    name: str
    component_id: str | None
    def addAddress(self, address: IPv4Address) -> None: ...

class LAN:
    bandwidth: int
    latency: float
    plr: float
    def addInterface(self, interface: Interface) -> None: ...

class Link:
    bandwidth: int
    latency: float
    plr: float
    def addInterface(self, interface: Interface) -> None: ...

class Service: ...

class Execute(Service):
    def __init__(self, shell: str, command: str) -> None: ...

class Install(Service):
    def __init__(self, url: str, path: str) -> None: ...

class RawPC:
    hardware_type: str
    disk_image: str
    component_id: str
    routable_control_ip: bool
    def addInterface(self, name: str) -> Interface: ...
    def addService(self, service: Service) -> None: ...
