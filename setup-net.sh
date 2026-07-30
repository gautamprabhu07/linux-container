#!/usr/bin/env bash
# Host-side networking setup for the container runtime.
#
# Creates a Linux bridge (a virtual switch) and a veth pair (a virtual
# ethernet cable), with one end of the cable (veth-host) plugged into the
# bridge on the host. contained.c moves the other end (veth-cont) into
# each container's own network namespace, renames it eth0, and configures
# it - which also means that end (and, with it, the whole pair) gets
# destroyed every time a container exits. So this script needs to run
# again before every container launch, and is written to make that cheap:
# it only recreates what's actually missing.
#
# Idempotent: safe to re-run. Only creates/configures what's missing.

set -euo pipefail

BRIDGE=br0
BRIDGE_IP=10.200.1.1/24
SUBNET=10.200.1.0/24
VETH_HOST=veth-host
VETH_CONT=veth-cont

if [[ $EUID -ne 0 ]]; then
	echo "error: must be run as root (creates network interfaces)." >&2
	echo "       try: sudo $0" >&2
	exit 1
fi

# --- bridge ---------------------------------------------------------------

if ip link show "$BRIDGE" &>/dev/null; then
	echo "=> bridge $BRIDGE already exists, leaving it alone."
else
	echo "=> creating bridge $BRIDGE..."
	# `ip link add name br0 type bridge` creates a new virtual switch
	# device. Any interface later attached to it (its "master") gets its
	# traffic forwarded/learned between the bridge's other ports, the same
	# way a physical Ethernet switch works.
	ip link add name "$BRIDGE" type bridge
fi

echo "=> bringing $BRIDGE up..."
# `ip link set br0 up` administratively brings the bridge device itself
# up so it can actually forward traffic - a freshly created bridge starts
# out DOWN. Re-running this on an already-up interface is a harmless no-op.
ip link set "$BRIDGE" up

if ip addr show dev "$BRIDGE" | grep -q "inet ${BRIDGE_IP%/*}/"; then
	echo "=> $BRIDGE already has $BRIDGE_IP, skipping."
else
	echo "=> assigning $BRIDGE_IP to $BRIDGE..."
	# `ip addr add 10.200.1.1/24 dev br0` gives the bridge itself an
	# address on the 10.200.1.0/24 subnet. This is what will act as the
	# container network's default gateway once containers get their own
	# addresses in the same subnet in a later step. We check first because
	# `ip addr add` errors with "File exists" if the address is already
	# assigned, which would otherwise break re-running this script.
	ip addr add "$BRIDGE_IP" dev "$BRIDGE"
fi

# --- veth pair --------------------------------------------------------------

# A veth pair is a single kernel object with two ends, not two independent
# interfaces: destroying either end destroys the whole pair. contained.c
# moves veth-cont into each container's own network namespace, and that
# namespace (and everything only reachable from it) is torn down the
# moment the container's last process exits - which takes veth-cont, and
# therefore veth-host along with it, even though veth-host itself was
# never explicitly touched. So checking only veth-host isn't enough: after
# a container has run, it's veth-cont that's actually gone, and the pair
# has to be rebuilt as a whole. We check both ends and, if either is
# missing, delete whichever one *is* still lingering (a half-pair with no
# working peer) before recreating - `ip link add ... peer name ...` fails
# with "File exists" if either name is still taken.
if ip link show "$VETH_HOST" &>/dev/null && ip link show "$VETH_CONT" &>/dev/null; then
	echo "=> veth pair $VETH_HOST <-> $VETH_CONT already exists, leaving it alone."
else
	for dev in "$VETH_HOST" "$VETH_CONT"; do
		if ip link show "$dev" &>/dev/null; then
			echo "=> removing stale $dev (its peer is gone)..."
			# `ip link delete <dev>` removes a link; for a veth end this
			# would also remove its peer if one still existed, but here
			# we already know the peer doesn't (that's why we're in this
			# branch), so this just clears the lingering half.
			ip link delete "$dev"
		fi
	done

	echo "=> creating veth pair $VETH_HOST <-> $VETH_CONT..."
	# `ip link add veth-host type veth peer name veth-cont` creates two
	# linked virtual ethernet interfaces at once - conceptually a single
	# cable with a plug at each end. Anything sent into one end comes out
	# the other. veth-host stays on the host and gets attached to the
	# bridge below; veth-cont is left as-is here, ready to be moved into a
	# container's network namespace by contained.c.
	ip link add "$VETH_HOST" type veth peer name "$VETH_CONT"

	echo "=> attaching $VETH_HOST to $BRIDGE..."
	# `ip link set veth-host master br0` attaches veth-host to the bridge,
	# the same way you'd plug a cable into a physical switch port. Frames
	# arriving on veth-host are now switched by br0 instead of being
	# handled by the host's own IP stack directly.
	ip link set "$VETH_HOST" master "$BRIDGE"
fi

echo "=> bringing $VETH_HOST up..."
# `ip link set veth-host up` brings the host-side end of the cable up so
# the bridge can actually use it - a newly created veth pair starts with
# both ends DOWN. veth-cont is deliberately left down/unconfigured: it
# isn't inside any namespace yet, so there's nothing useful for it to do
# until a container claims it.
ip link set "$VETH_HOST" up

# --- outbound internet access (IP forwarding + NAT) ------------------------

# Containers only have addresses in $SUBNET, which nothing outside this
# host knows how to route to. Two things are needed for them to reach the
# internet: the host must actually forward packets between br0 and its
# real uplink (off by default), and outbound packets need their source
# address rewritten to the host's own address on that uplink (NAT/
# masquerade), since the real internet can't route return traffic back to
# a private 10.200.1.0/24 address either.

if [[ "$(sysctl -n net.ipv4.ip_forward)" == "1" ]]; then
	echo "=> net.ipv4.ip_forward already enabled, skipping."
else
	echo "=> enabling net.ipv4.ip_forward..."
	# `sysctl -w net.ipv4.ip_forward=1` flips the kernel from only ever
	# routing packets addressed to itself, to also forwarding packets
	# between interfaces (br0 <-> the real uplink) - without this,
	# container traffic reaches the host and stops there.
	sysctl -w net.ipv4.ip_forward=1 >/dev/null
fi

if ! command -v iptables &>/dev/null; then
	echo "error: iptables not found." >&2
	echo "       install it with: sudo apt install iptables" >&2
	echo "       (this host's kernel already supports NAT/masquerade -" >&2
	echo "       nf_nat and xt_MASQUERADE modules are present under" >&2
	echo "       /lib/modules/$(uname -r)/ - only the userspace iptables" >&2
	echo "       command itself is missing)" >&2
	exit 1
fi

# `ip route show default` prints this host's current default route, e.g.
# "default via 192.168.1.1 dev eth0 proto ...". We pull out whatever
# follows "dev" rather than hardcoding an interface name, since that
# differs across hosts (and even across WSL2 reboots).
DEFAULT_IFACE=$(ip route show default 2>/dev/null \
	| awk '/^default/ {for (i = 1; i <= NF; i++) if ($i == "dev") { print $(i + 1); exit }}')

if [[ -z "$DEFAULT_IFACE" ]]; then
	echo "error: couldn't detect a default route/interface (ip route show default)." >&2
	echo "       NAT needs to know which interface to masquerade outbound traffic through." >&2
	exit 1
fi
echo "=> detected default outbound interface: $DEFAULT_IFACE"

# `iptables -t nat -C ...` ("check") succeeds silently if an identical
# rule already exists and fails otherwise - the standard way to make an
# iptables rule idempotent, since -A ("append") would otherwise duplicate
# it on every re-run.
if iptables -t nat -C POSTROUTING -s "$SUBNET" -o "$DEFAULT_IFACE" -j MASQUERADE 2>/dev/null; then
	echo "=> MASQUERADE rule for $SUBNET via $DEFAULT_IFACE already present, skipping."
else
	echo "=> adding MASQUERADE rule for $SUBNET via $DEFAULT_IFACE..."
	# `iptables -t nat -A POSTROUTING -s 10.200.1.0/24 -o <iface> -j
	# MASQUERADE` rewrites the source address of outbound packets from the
	# container subnet to the host's own address on $DEFAULT_IFACE as they
	# leave - "POSTROUTING" meaning this happens after routing has already
	# decided which interface the packet is leaving through.
	iptables -t nat -A POSTROUTING -s "$SUBNET" -o "$DEFAULT_IFACE" -j MASQUERADE
fi

# This isn't a rule we add - just a heads-up. A fresh install's FORWARD
# chain defaults to ACCEPT, which is all that's needed here, but some
# setups (Docker Engine's own iptables management, a firewall front-end
# like ufw) change it to DROP. If that's happened, MASQUERADE above is
# necessary but not sufficient: packets get dropped in FORWARD before NAT
# postrouting is ever reached, and this script won't know to fix that for
# you since doing so could conflict with whatever set the policy that way.
FORWARD_POLICY=$(iptables -S FORWARD | awk '/^-P FORWARD/ {print $3}')
if [[ "$FORWARD_POLICY" != "ACCEPT" ]]; then
	echo "warning: FORWARD chain default policy is $FORWARD_POLICY, not ACCEPT." >&2
	echo "         container traffic may still be dropped even with the MASQUERADE" >&2
	echo "         rule in place - check 'iptables -S FORWARD' and whatever set that" >&2
	echo "         policy (Docker, ufw, etc.) before assuming NAT alone will work." >&2
fi

echo
echo "=> done. Current state:"
for dev in "$BRIDGE" "$VETH_HOST" "$VETH_CONT"; do
	ip -brief link show "$dev"
done
ip -brief addr show dev "$BRIDGE"
echo "net.ipv4.ip_forward = $(sysctl -n net.ipv4.ip_forward)"
iptables -t nat -S POSTROUTING
