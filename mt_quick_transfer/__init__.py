"""Interoperable Python implementation of MT Manager 2.26.13 Quick Transfer (文件快传)."""

from .protocol import (
    MAGIC_FILE,
    MAGIC_TEXT,
    MAGIC_UDP,
    UDP_PORT_BASE,
    UDP_PORT_COUNT,
    MDNS_SERVICE_TYPE,
    PeerEndpoint,
    TransferOffer,
    FileSummary,
    ManifestEntry,
    compute_text_preview,
    encode_qr_payload,
    parse_qr_payload,
    compute_verification_code,
)
from .identity import TransferIdentity, TLSConnection, BufferedDataStream
from .discovery import UdpDiscoveryResponder, scan_peers, probe_peer_tls, MdnsDiscoveryResponder
from .receiver import QuickTransferReceiver, ReceiveResult
from .sender import QuickTransferSender, SendResult

__all__ = [
    "MAGIC_FILE",
    "MAGIC_TEXT",
    "MAGIC_UDP",
    "UDP_PORT_BASE",
    "UDP_PORT_COUNT",
    "MDNS_SERVICE_TYPE",
    "PeerEndpoint",
    "TransferOffer",
    "FileSummary",
    "ManifestEntry",
    "compute_text_preview",
    "encode_qr_payload",
    "parse_qr_payload",
    "compute_verification_code",
    "TransferIdentity",
    "TLSConnection",
    "BufferedDataStream",
    "UdpDiscoveryResponder",
    "MdnsDiscoveryResponder",
    "scan_peers",
    "probe_peer_tls",
    "QuickTransferReceiver",
    "ReceiveResult",
    "QuickTransferSender",
    "SendResult",
]
