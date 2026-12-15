# Secure network transports

The secure-transports branch uses the operating system's WireGuard and TLS
implementations. It does not install or modify nftables, iptables, UFW, or
any firewall policy. USB/IP services may therefore remain reachable on the
LAN by independently configured clients; pi-keyboard's own clients are
pinned to a private overlay.

## Overlay

The Zero owns `pk0` and `/etc/pi-keyboard/wireguard`. Each PC gets an
independent WireGuard private key generated locally in
`/etc/pi-keyboard/wireguard/private.key` (mode `0600`). Only public keys
cross the authenticated SSH bootstrap. The defaults are `10.77.0.1/24` for
the Zero and `10.77.0.2+` for peers. Change `/etc/pi-keyboard/security.env`
before adding peers if that range conflicts with an existing route.

The generated `AllowedIPs` routes contain only the explicit overlay peer
addresses; no default route or Internet traffic is sent through `pk0`.

Install the Zero helpers as root:

```sh
zero/security/install-security.sh
/usr/local/lib/pi-keyboard/enable-https
```

Then use the SSH-host-key-verified machine workflow to provision a peer:

```sh
tools/pk-remote.sh secure user@pc PC_ID 10.77.0.2
```

It installs `wireguard-tools` on the peer, creates the peer key there,
configures both peers, starts `pk0`, and copies only the public TLS CA
certificate to the PC. The peer agent requires `wg_zero_ip`, `tls_ca`, and
optionally `api_host` in `/etc/pi-keyboard-agent.conf`. It uses HTTPS with
normal certificate verification, sends PKCAP over the overlay, and attaches
USB/IP only to `wg_zero_ip`. Missing CA or WireGuard handshake means no
fallback to a LAN address.

For UDP receivers, provision `/etc/pi-keyboard/receiver.env`:

```ini
PKRECV_BIND=--bind 10.77.0.2
```

This binds `pkrecv` to the overlay address. The daemon refuses a UDP endpoint
until the corresponding PC has an assigned WireGuard address, so a patchbay
link cannot silently continue using an older LAN target.

## HTTPS

`pkweb` binds only to `127.0.0.1:8080`. `/usr/local/lib/pi-keyboard/enable-https`
installs/activates Caddy, creates the local CA and leaf, validates its config,
and exposes HTTPS on `8443`. The CA certificate is `/etc/pi-keyboard/tls/ca.crt`; install
it as a trusted authority on each administrative browser/PC. The private CA
key stays root-readable; the TLS leaf key is group-readable only by Caddy and
is never returned by an API. The template uses port `8443` and `pi-keyboard.local`; adapt the SAN
values in `security.env`, regenerate the leaf, and update Caddy before use.

## Bluetooth

The BLE Pico path already sets LE Secure Connections plus bonding and does
not enqueue HID reports until `HCI_EVENT_ENCRYPTION_CHANGE` confirms link
encryption. It restricts first pairing to the pair window or an already
bonded, selected peer. Just Works encrypts traffic but cannot authenticate
the first pairing against an active MITM; authenticated SSH provisioning does
not remove that Bluetooth limitation. Pico bonds remain RAM-backed rather
than being written blindly into the A/B firmware flash.

On the PC, the BlueZ `NoInputNoOutput` agent accepts Just Works only for a
name currently requested by the authenticated HTTPS graph; it rejects an
unsolicited device or service authorization. The Zero's existing pairing
window and peer gate provide the corresponding device-side check.

## Validation and recovery

Run `wg show pk0 latest-handshakes` on both systems and ping the explicit
overlay addresses before enabling a patchbay route. Verify HTTPS with the
installed CA (never `curl -k`). If a peer is unavailable, the agent leaves
USB/IP detached and sends no sensitive capability report; it does not retry
against the LAN address. Remove a peer with `pk-wg-zero remove-peer PC_ID`.
