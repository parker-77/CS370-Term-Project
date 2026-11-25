"""The handout 10.3 boundary, as a test: the product's only network activity is
its own LAN interface, and that code lives in exactly one file."""
import ast
import os
import re
import unittest

UI = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
REPO = os.path.dirname(UI)

NETWORK_MODULES = {"socket", "socketserver", "http", "urllib", "ssl", "ftplib", "smtplib", "poplib",
                   "imaplib", "telnetlib", "xmlrpc", "asyncio", "selectors", "requests", "aiohttp"}
# bouquet_web may use these: listening, parsing a request path. No client modules.
SERVER_ONLY = {"http.server", "socketserver", "urllib.parse", "ipaddress"}


def product_sources():
    for base, dirs, files in os.walk(UI):
        dirs[:] = [d for d in dirs if d not in ("tests", "__pycache__")]
        for f in files:
            if f.endswith(".py"):
                yield os.path.join(base, f)


def imports(path):
    with open(path, encoding="utf-8") as f:
        tree = ast.parse(f.read(), path)
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            for a in node.names:
                yield a.name
        elif isinstance(node, ast.ImportFrom) and node.module and not node.level:
            yield node.module


class Boundary(unittest.TestCase):
    def test_only_bouquet_web_imports_networking(self):
        for path in product_sources():
            net = {m for m in imports(path) if m.split(".")[0] in NETWORK_MODULES}
            if os.path.basename(path) == "bouquet_web.py":
                self.assertLessEqual(net, SERVER_ONLY, path)
            else:
                self.assertEqual(net, set(), path)

    def test_bouquet_web_never_dials_out(self):
        with open(os.path.join(UI, "bouquet_web.py"), encoding="utf-8") as f:
            text = f.read()
        for call in ("connect(", "create_connection", "urlopen", "HTTPConnection", "getaddrinfo",
                     "gethostbyname", "sendto("):
            self.assertNotIn(call, text)

    def test_c_core_has_no_ip_networking(self):
        pattern = re.compile(r"\b(AF_INET6?|PF_INET6?|getaddrinfo|gethostbyname|inet_pton|inet_addr|curl)\b")
        for top in ("src", "config"):
            for base, _, files in os.walk(os.path.join(REPO, top)):
                for f in files:
                    if f.endswith((".c", ".h")):
                        with open(os.path.join(base, f), encoding="utf-8", errors="replace") as fh:
                            hits = pattern.findall(fh.read())
                        self.assertEqual(hits, [], os.path.join(base, f))


if __name__ == "__main__":
    unittest.main()
