# SPDX-License-Identifier: Apache-2.0
"""A plain HTTP server that listens on a vsock port instead of TCP, on the
Linux host. The unmodified QNX curl reaches it through libvsock's address
mapping. Usage: python3 http_vsock_server.py PORT DIRECTORY"""
import functools
import http.server
import socket
import sys


class VsockHTTPServer(http.server.ThreadingHTTPServer):
    address_family = socket.AF_VSOCK

    def server_bind(self):
        self.socket.bind(self.server_address)
        self.server_name = "vsock-host"
        self.server_port = self.server_address[1]


class Handler(http.server.SimpleHTTPRequestHandler):
    def address_string(self):
        return "CID %s port %s" % self.client_address[:2]


port = int(sys.argv[1])
handler = functools.partial(Handler, directory=sys.argv[2])
srv = VsockHTTPServer((socket.VMADDR_CID_ANY, port), handler)
print("http over vsock: serving %s on vsock port %d" % (sys.argv[2], port), flush=True)
srv.serve_forever()
