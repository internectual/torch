#!/usr/bin/env python3
"""Host-side worker for a single confirmed IPv4 game UDP listener.

stdin stays open only while the parent is still hosting on that socket. stdout
is a line protocol for the current effective WAN address, or "-" on loss.
"""

import argparse
import http.client
import ipaddress
import os
import secrets
import selectors
import socket
import struct
import sys
import time
from urllib.parse import urljoin, urlsplit
from xml.etree import ElementTree as ET
from xml.sax.saxutils import escape


LEASE = 300
RENEW = 90
RETRY = 25
MAX_XML = 65536
SSDP = ("239.255.255.250", 1900)
SERVICES = (
    "urn:schemas-upnp-org:service:WANIPConnection:2",
    "urn:schemas-upnp-org:service:WANIPConnection:1",
    "urn:schemas-upnp-org:service:WANPPPConnection:1",
)


class IGDError(OSError):
    pass


class SOAPFault(IGDError):
    def __init__(self, code):
        self.code = code
        super().__init__(f"router error {code}")


def local_name(tag):
    return tag.rsplit("}", 1)[-1]


def xml_values(element):
    return {local_name(x.tag): (x.text or "").strip() for x in element}


def default_gateway(path="/proc/net/route"):
    routes = []
    with open(path, encoding="ascii") as stream:
        for row in list(stream)[1:]:
            fields = row.split()
            if len(fields) >= 8 and fields[1] == fields[7] == "00000000" and int(fields[3], 16) & 3 == 3:
                gateway = socket.inet_ntoa(struct.pack("<I", int(fields[2], 16)))
                if gateway != "0.0.0.0":
                    routes.append((int(fields[6]), gateway))
    if not routes:
        raise IGDError("no IPv4 default gateway")
    return min(routes)[1]


def gateway_url(url, gateway):
    parsed = urlsplit(url)
    # No hostname resolution, alternate host, userinfo, HTTPS, or redirects.
    # A spoofed SSDP description cannot cause requests to arbitrary machines.
    if (parsed.scheme != "http" or parsed.hostname != gateway or parsed.username is not None
            or parsed.password is not None or parsed.fragment or not parsed.path.startswith("/")):
        raise IGDError("ignored a UPnP URL outside the IPv4 default gateway")
    port = parsed.port or 80
    return port, parsed.path + ("?" + parsed.query if parsed.query else "")


def read_xml(gateway, url, method="GET", body=None, headers=None):
    port, resource = gateway_url(url, gateway)
    conn = http.client.HTTPConnection(gateway, port, timeout=2)
    try:
        conn.request(method, resource, body, headers or {})
        reply = conn.getresponse()
        if reply.status not in (200, 500):
            raise IGDError(f"unexpected HTTP status {reply.status}")
        data = reply.read(MAX_XML + 1)
        if len(data) > MAX_XML or b"\x00" in data or b"<!DOCTYPE" in data or b"<!ENTITY" in data:
            raise IGDError("unsupported UPnP XML")
        root = ET.fromstring(data)
        if reply.status == 500:
            code = next(((x.text or "").strip() for x in root.iter() if local_name(x.tag) == "errorCode"), "unknown")
            raise SOAPFault(code)
        return root
    finally:
        conn.close()


def discover(gateway, lan):
    locations = []
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind((lan, 0))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton(lan))
        sock.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 2)
        for target in ("urn:schemas-upnp-org:device:InternetGatewayDevice:1",
                       "urn:schemas-upnp-org:device:InternetGatewayDevice:2", *SERVICES):
            message = (f'M-SEARCH * HTTP/1.1\r\nHOST: {SSDP[0]}:{SSDP[1]}\r\n'
                       f'MAN: "ssdp:discover"\r\nMX: 1\r\nST: {target}\r\n\r\n')
            sock.sendto(message.encode("ascii"), SSDP)
        end = time.monotonic() + 1.6
        for _ in range(128):
            left = end - time.monotonic()
            if left <= 0 or len(locations) >= 4:
                break
            sock.settimeout(left)
            try:
                packet, source = sock.recvfrom(4096)
            except TimeoutError:
                break
            lines = packet.decode("iso-8859-1").splitlines()
            if source[0] != gateway or not lines or not lines[0].startswith("HTTP/1.1 200"):
                continue
            for line in lines[1:]:
                key, _, value = line.partition(":")
                if key.strip().lower() == "location":
                    url = value.strip()
                    try:
                        gateway_url(url, gateway)
                    except (ValueError, IGDError):
                        continue
                    if url not in locations:
                        locations.append(url)
    for description in locations:
        try:
            root = read_xml(gateway, description)
            base = xml_values(root).get("URLBase") or description
            types = {local_name(x.tag): (x.text or "").strip() for x in root.iter()
                     if local_name(x.tag) == "deviceType" and (x.text or "").find(":InternetGatewayDevice:") >= 0}
            if not types:
                continue
            matches = []
            for element in root.iter():
                if local_name(element.tag) != "service":
                    continue
                props = xml_values(element)
                kind = props.get("serviceType", "")
                if kind not in SERVICES or not props.get("controlURL"):
                    continue
                url = urljoin(base, props["controlURL"])
                gateway_url(url, gateway)
                matches.append((SERVICES.index(kind), url, kind))
            if matches:
                _, url, kind = min(matches)
                return url, kind
        except (OSError, http.client.HTTPException, ET.ParseError, ValueError):
            continue
    raise IGDError("no UPnP IGD response from the IPv4 default gateway")


class Mapping:
    def __init__(self, gateway, control, service, lan, port):
        gateway_url(control, gateway)
        if service not in SERVICES or not 1 <= port <= 65535:
            raise IGDError("invalid IGD service or port")
        self.gateway, self.control, self.service = gateway, control, service
        self.lan, self.port = lan, str(port)
        self.label = "Torch " + secrets.token_hex(6)
        self.key = {"NewRemoteHost": "", "NewExternalPort": self.port, "NewProtocol": "UDP"}

    def action(self, action, values=None):
        fields = "".join(f"<{k}>{escape(v)}</{k}>" for k, v in (values or {}).items())
        body = (f'<?xml version="1.0"?>'
                f'<s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/">'
                f'<s:Body><u:{action} xmlns:u="{self.service}">{fields}'
                f'</u:{action}></s:Body></s:Envelope>').encode("ascii")
        root = read_xml(self.gateway, self.control, "POST", body, {
            "Content-Type": 'text/xml; charset="utf-8"',
            "SOAPAction": f'"{self.service}#{action}"',
        })
        response = next((x for x in root.iter() if local_name(x.tag) == action + "Response"), None)
        if response is None:
            raise IGDError(f"missing {action} response")
        return xml_values(response)

    def lookup(self):
        try:
            return self.action("GetSpecificPortMappingEntry", self.key)
        except SOAPFault as error:
            if error.code != "714":  # NoSuchEntryInArray
                raise
            return {}

    def owns(self, entry):
        return (entry.get("NewInternalClient"), entry.get("NewInternalPort"), entry.get("NewPortMappingDescription")) == (
            self.lan, self.port, self.label)

    def refresh(self, still_hosting=lambda: True):
        address = ipaddress.IPv4Address(self.action("GetExternalIPAddress").get("NewExternalIPAddress", ""))
        if not address.is_global or address.is_multicast or address.is_reserved:
            raise IGDError("router has no public IPv4 (possible double NAT or CGNAT)")
        mapped = self.lookup()
        if mapped and not self.owns(mapped):
            raise IGDError(f"UDP {self.port} already has a mapping; left it untouched")
        if not still_hosting():
            raise IGDError("game stopped hosting before mapping")
        self.action("AddPortMapping", self.key | {
            "NewInternalPort": self.port, "NewInternalClient": self.lan,
            "NewEnabled": "1", "NewPortMappingDescription": self.label, "NewLeaseDuration": str(LEASE),
        })
        entry = self.lookup()
        lease = int(entry.get("NewLeaseDuration", "0"))
        if not self.owns(entry) or entry.get("NewEnabled") not in ("1", "true") or lease <= 0:
            raise IGDError("router did not confirm a finite enabled lease")
        return str(address), max(1, min(RENEW, lease / 2))

    def remove(self):
        if self.owns(self.lookup()):
            self.action("DeletePortMapping", self.key)


def choose_mapping(bind, port):
    gateway = default_gateway()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.connect((gateway, 1900))  # route selection only
        lan = sock.getsockname()[0]
    if bind not in ("0.0.0.0", lan) or not ipaddress.IPv4Address(lan).is_private or lan.startswith("127."):
        raise IGDError("game socket is not bound on the IPv4 default gateway's LAN")
    control, service = discover(gateway, lan)
    return Mapping(gateway, control, service, lan, port)


def run(bind, port, lifetime):
    if not 1 <= port <= 65535:
        raise IGDError("invalid UDP port")
    mapper = None
    address = None
    errors = (OSError, http.client.HTTPException, ET.ParseError, ValueError)
    with selectors.DefaultSelector() as selector:
        selector.register(lifetime, selectors.EVENT_READ)
        try:
            delay = 0
            while not selector.select(delay):
                try:
                    if mapper is None:
                        mapper = choose_mapping(bind, port)
                    current, delay = mapper.refresh(lambda: not selector.select(0))
                    if current != address:
                        address = current
                        print(address, flush=True)
                        print(f"[torch] UPnP mapped UDP {port}; WAN IPv4 {address}", file=sys.stderr, flush=True)
                except errors as error:
                    address = None
                    print("-", flush=True)
                    print(f"[torch] UPnP UDP {port}: {error}", file=sys.stderr, flush=True)
                    if mapper is not None:
                        try:
                            mapper.remove()
                        except errors:
                            pass  # finite leases expire if the router cannot be reached
                        mapper = None
                    delay = RETRY
        except BrokenPipeError:
            pass  # the game exited while the router was responding
        finally:
            if mapper is not None:
                try:
                    mapper.remove()
                except errors as error:
                    print(f"[torch] UPnP cleanup deferred to the lease: {error}", file=sys.stderr, flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("bind", type=str)
    parser.add_argument("port", type=int)
    args = parser.parse_args()
    run(str(ipaddress.IPv4Address(args.bind)), args.port, sys.stdin.fileno())
