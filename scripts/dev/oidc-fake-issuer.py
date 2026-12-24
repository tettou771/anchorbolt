#!/usr/bin/env python3
"""Loopback-only OpenID provider for oidc-smoke.sh; standard library only.

Mode JSON is reloaded on every request. Logs contain only method, known route
and status: never query strings, request bodies, cookies or credentials.
"""

import argparse
import base64
import binascii
import hashlib
import hmac
import json
import secrets
import ssl
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, unquote_plus, urlencode, urlsplit


def b64url(value):
    return base64.urlsafe_b64encode(value).decode("ascii").rstrip("=")


def parameters(value):
    values = parse_qs(value, keep_blank_values=True, max_num_fields=32)
    if any(len(items) != 1 for items in values.values()):
        raise ValueError("duplicate parameter")
    return {key: items[0] for key, items in values.items()}


class Issuer(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, options):
        self.options = options
        self.codes = {}
        self.lock = threading.Lock()
        super().__init__(("127.0.0.1", options.port), Handler)

    def handle_error(self, request, client_address):
        # A traceback from malformed input must not expose a request or secret.
        pass


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *_args):
        pass  # BaseHTTPRequestHandler includes the query string by default.

    def reply(self, status, body=None, location=None, content_type="application/json"):
        route = urlsplit(self.path).path
        if status == 400 and route == "/authorize":
            # Invalid authorization requests stay here: never redirect an
            # unvalidated redirect_uri, and never echo request values.
            data = b"<!doctype html><title>Invalid request</title><p>Invalid authorization request.</p>"
            content_type = "text/html; charset=utf-8"
        else:
            data = json.dumps(body if body is not None else {}).encode("utf-8")
        self.send_response(status)
        if content_type is not None:
            self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        if location is not None:
            self.send_header("Location", location)
        self.end_headers()
        self.wfile.write(data)
        if self.server.options.log:
            if route not in ("/.well-known/openid-configuration", "/authorize", "/token", "/jwks"):
                route = "<other>"
            with self.server.lock:
                with open(self.server.options.log, "a", encoding="utf-8") as log:
                    log.write(f"{self.command} {route} {status}\n")

    def mode(self):
        try:
            value = json.loads(Path(self.server.options.mode_file).read_text(encoding="utf-8"))
        except FileNotFoundError:
            return {}
        if not isinstance(value, dict):
            raise ValueError("mode must be an object")
        return value

    def do_GET(self):
        try:
            self.get(self.mode())
        except (ValueError, OSError, TypeError):
            self.reply(400, {"error": "invalid_request"})

    def get(self, mode):
        options = self.server.options
        path = urlsplit(self.path).path
        if path == "/.well-known/openid-configuration":
            if mode.get("redirect_discovery"):
                self.reply(302, location=options.issuer + "/elsewhere")
                return
            discovery = {
                "issuer": mode.get("discovery_issuer", options.issuer),
                "authorization_endpoint": options.issuer + "/authorize",
                "token_endpoint": mode.get("token_endpoint", options.issuer + "/token"),
                "jwks_uri": options.issuer + "/jwks",
                "response_types_supported": ["code"],
                "subject_types_supported": ["public"],
                "id_token_signing_alg_values_supported": ["HS256"],
                "code_challenge_methods_supported": ["S256"],
                "token_endpoint_auth_methods_supported": ["client_secret_basic"],
                "scopes_supported": ["openid"],
            }
            if mode.get("omit_s256"):
                discovery.pop("code_challenge_methods_supported")
            self.reply(200, discovery)
        elif path == "/jwks":
            self.reply(200, {"keys": []})
        elif path == "/authorize":
            query = parameters(urlsplit(self.path).query)
            valid = (
                query.get("response_type") == "code"
                and query.get("client_id") == options.client_id
                and query.get("redirect_uri") == options.redirect_uri
                and "openid" in query.get("scope", "").split()
                and all(query.get(key) for key in ("state", "nonce", "code_challenge"))
                and query.get("code_challenge_method") == "S256"
            )
            if not valid:
                self.reply(400, {"error": "invalid_request"})
                return
            code = secrets.token_urlsafe(32)
            now = time.monotonic()
            with self.server.lock:
                self.server.codes = {
                    key: item for key, item in self.server.codes.items() if item["expires"] > now
                }
                self.server.codes[code] = {
                    "expires": now + 60,
                    "challenge": query["code_challenge"],
                    "nonce": query["nonce"],
                    "redirect_uri": query["redirect_uri"],
                    "sub": mode.get("sub", "user-1"),
                }
            separator = "&" if "?" in options.redirect_uri else "?"
            self.reply(302, location=options.redirect_uri + separator + urlencode({
                "code": code, "state": query["state"],
            }))
        else:
            self.reply(404, {"error": "not_found"})

    def client_authenticated(self):
        options = self.server.options
        headers = self.headers.get_all("Authorization", [])
        if len(headers) != 1:
            return False
        scheme, _, value = headers[0].partition(" ")
        if scheme.lower() != "basic":
            return False
        try:
            decoded = base64.b64decode(value, validate=True).decode("utf-8")
            client, separator, secret = decoded.partition(":")
            # OIDC client_secret_basic uses form-encoded credentials before Base64.
            return bool(separator) and (
                hmac.compare_digest(unquote_plus(client).encode(), options.client_id.encode())
                and hmac.compare_digest(unquote_plus(secret).encode(), options.client_secret.encode())
            )
        except (ValueError, UnicodeError, binascii.Error):
            return False

    def do_POST(self):
        try:
            self.post(self.mode())
        except (ValueError, OSError, TypeError):
            self.reply(400, {"error": "invalid_request"})

    def post(self, mode):
        if urlsplit(self.path).path != "/token":
            self.reply(404, {"error": "not_found"})
            return
        if self.headers.get_content_type() != "application/x-www-form-urlencoded":
            self.reply(400, {"error": "invalid_request"})
            return
        length = int(self.headers.get("Content-Length", "0"))
        if not 0 < length <= 65536:
            self.reply(400, {"error": "invalid_request"})
            return
        form = parameters(self.rfile.read(length).decode("utf-8"))
        # Pop before checking auth, redirect URI or PKCE: the first attempt burns
        # the code even on failure, and concurrent attempts cannot both redeem it.
        with self.server.lock:
            code = self.server.codes.pop(form.get("code", ""), None)
        if not self.client_authenticated():
            self.reply(401, {"error": "invalid_client"})
            return
        if mode.get("redirect_token"):
            self.reply(302, location=self.server.options.issuer + "/elsewhere")
            return
        if "token_status" in mode:
            self.reply(int(mode["token_status"]), {"error": "forced_status"})
            return
        verifier = form.get("code_verifier", "")
        challenge = b64url(hashlib.sha256(verifier.encode("utf-8")).digest())
        if (form.get("grant_type") != "authorization_code" or code is None
                or code["expires"] <= time.monotonic()
                or form.get("redirect_uri") != code["redirect_uri"]
                or not verifier
                or not hmac.compare_digest(challenge.encode(), code["challenge"].encode())):
            self.reply(400, {"error": "invalid_grant"})
            return
        options = self.server.options
        now = int(time.time())
        payload = {
            "iss": mode.get("iss", options.issuer),
            "aud": mode.get("aud", options.client_id),
            "sub": code["sub"],
            "iat": now + mode.get("iat_offset", 0),
            "exp": now + 3600 + mode.get("exp_offset", 0),
            "nonce": mode.get("nonce", code["nonce"]),
            "auth_time": now,
        }
        for claim in mode.get("omit", []):
            payload.pop(claim, None)
        header = {"alg": "HS256", "typ": "JWT"}
        signing_input = ".".join(b64url(json.dumps(item, separators=(",", ":")).encode())
                                 for item in (header, payload))
        signature = hmac.new(options.client_secret.encode(), signing_input.encode(), hashlib.sha256)
        self.reply(200, {
            "access_token": secrets.token_urlsafe(32),
            "token_type": "Bearer",
            "expires_in": 3600,
            "id_token": signing_input + "." + b64url(signature.digest()),
        }, content_type=mode.get("token_content_type", "application/json"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--cert")
    parser.add_argument("--key")
    parser.add_argument("--plain-http", action="store_true")
    parser.add_argument("--issuer", required=True)
    parser.add_argument("--client-id", required=True)
    parser.add_argument("--client-secret", required=True)
    parser.add_argument("--redirect-uri", required=True)
    parser.add_argument("--mode-file", required=True)
    parser.add_argument("--log")
    options = parser.parse_args()
    if not 1 <= options.port <= 65535:
        parser.error("--port must be between 1 and 65535")
    if not options.plain_http and not (options.cert and options.key):
        parser.error("HTTPS needs --cert and --key (or select --plain-http)")
    context = None
    if not options.plain_http:
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(options.cert, options.key)
    with Issuer(options) as server:
        if context:
            server.socket = context.wrap_socket(server.socket, server_side=True)
        print("ready", flush=True)
        server.serve_forever()


if __name__ == "__main__":
    main()
