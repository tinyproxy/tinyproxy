#!/bin/sh

# testsuite runner for tinyproxy
#
# Copyright (C) 2009 Michael Adam <obnox@samba.org>
#
# This program is free software; you can redistribute it and/or modify it
# under the terms of the GNU General Public License as published by the Free
# Software Foundation; either version 2 of the License, or (at your option)
# any later version.
#
# This program is distributed in the hope that it will be useful, but WITHOUT
# ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
# FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License for
# more details.
#
# You should have received a copy of the GNU General Public License along with
# this program; if not, see <http://www.gnu.org/licenses/>.


SCRIPTS_DIR=$(cd "$(dirname "$0")" && pwd)
BASEDIR=$SCRIPTS_DIR/../..
TESTS_DIR=$SCRIPTS_DIR/..
TESTENV_DIR=$TESTS_DIR/env
LOG_DIR=$TESTENV_DIR/var/log

TINYPROXY_IP=127.0.0.2
TINYPROXY_PORT=12321
TINYPROXY_USER=$(id -un)
TINYPROXY_PID_DIR=$TESTENV_DIR/var/run/tinyproxy
TINYPROXY_PID_FILE=$TINYPROXY_PID_DIR/tinyproxy.pid
TINYPROXY_LOG_DIR=$LOG_DIR/tinyproxy
TINYPROXY_LOG_FILE=$TINYPROXY_LOG_DIR/tinyproxy.log
TINYPROXY_DATA_DIR=$TESTENV_DIR/usr/share/tinyproxy
TINYPROXY_CONF_DIR=$TESTENV_DIR/etc/tinyproxy
TINYPROXY_CONF_FILE=$TINYPROXY_CONF_DIR/tinyproxy.conf
TINYPROXY_FILTER_FILE=$TINYPROXY_CONF_DIR/filter
TINYPROXY_STDERR_LOG=$TINYPROXY_LOG_DIR/tinyproxy.stderr.log
TINYPROXY_BIN=$BASEDIR/src/tinyproxy
TINYPROXY_STATHOST_IP="127.0.0.127"

WEBSERVER_IP=127.0.0.3
WEBSERVER_PORT=32123
WEBSERVER_PID_DIR=$TESTENV_DIR/var/run/webserver
WEBSERVER_PID_FILE=$WEBSERVER_PID_DIR/webserver.pid
WEBSERVER_LOG_DIR=$TESTENV_DIR/var/log/webserver
WEBSERVER_BIN_FILE=webserver.pl
WEBSERVER_BIN=$SCRIPTS_DIR/$WEBSERVER_BIN_FILE

WEBCLIENT_LOG=$LOG_DIR/webclient.log
WEBCLIENT_BIN=$SCRIPTS_DIR/webclient.pl

provision_initial() {
	if test -e "$TESTENV_DIR" ; then
		TESTENV_DIR_OLD=$TESTENV_DIR.old
		if test -e "$TESTENV_DIR_OLD" ; then
			rm -rf "$TESTENV_DIR_OLD"
		fi
		mv "$TESTENV_DIR" "$TESTENV_DIR".old
	fi

	mkdir -p "$LOG_DIR"
}

provision_tinyproxy() {
	mkdir -p "$TINYPROXY_DATA_DIR"
	cp "$BASEDIR"/data/templates/default.html "$TINYPROXY_DATA_DIR"
	cp "$BASEDIR"/data/templates/debug.html "$TINYPROXY_DATA_DIR"
	cp "$BASEDIR"/data/templates/stats.html "$TINYPROXY_DATA_DIR"
	mkdir -p "$TINYPROXY_PID_DIR"
	mkdir -p "$TINYPROXY_LOG_DIR"
	mkdir -p "$TINYPROXY_CONF_DIR"

	cat >>"$TINYPROXY_CONF_FILE"<<EOF
User $TINYPROXY_USER
#Group $TINYPROXY_GROUP
Port $TINYPROXY_PORT
#Bind $TINYPROXY_IP
Listen $TINYPROXY_IP
Timeout 600
StatHost "$TINYPROXY_STATHOST_IP"
DefaultErrorFile "$TINYPROXY_DATA_DIR/debug.html"
ErrorFile 400 "$TINYPROXY_DATA_DIR/debug.html"
ErrorFile 403 "$TINYPROXY_DATA_DIR/debug.html"
ErrorFile 501 "$TINYPROXY_DATA_DIR/debug.html"
ErrorFile 502 "$TINYPROXY_DATA_DIR/debug.html"
StatFile "$TINYPROXY_DATA_DIR/stats.html"
Logfile "$TINYPROXY_LOG_FILE"
PidFile "$TINYPROXY_PID_FILE"
LogLevel Info
MaxClients 100
Allow 127.0.0.0/8
ViaProxyName "tinyproxy"
#DisableViaHeader Yes
ConnectPort 443
ConnectPort 563
#FilterURLs On
Filter "$TINYPROXY_FILTER_FILE"
XTinyproxy Yes
AddHeader "X-My-Header1" "Powered by Tinyproxy"
AddHeader "X-My-Header2" "Powered by Tinyproxy"
AddHeader "X-My-Header3" "Powered by Tinyproxy"
Upstream http 255.255.255.255:65535 ".invalid"
Upstream http 255.255.255.255:65535 "fqdn-rule.test."
Upstream http user:pass@$WEBSERVER_IP:$WEBSERVER_PORT "::1"
Upstream http $WEBSERVER_IP:$WEBSERVER_PORT "2001:db8::/32"
Upstream http user:pass@$WEBSERVER_IP:$WEBSERVER_PORT "192.0.2.1"
Upstream http user:pass@$WEBSERVER_IP:$WEBSERVER_PORT "upstream.example.invalid"
EOF

cat << 'EOF' > "$TINYPROXY_FILTER_FILE"
.*\.google-analytics\.com$
EOF
}

start_tinyproxy() {
	printf "starting tinyproxy..."
	$VALGRIND "$TINYPROXY_BIN" -c "$TINYPROXY_CONF_FILE" 2> "$TINYPROXY_STDERR_LOG"
	echo " done (listening on $TINYPROXY_IP:$TINYPROXY_PORT)"
}

reload_config() {
	printf "signaling tinyproxy to reload config..."
	pid=$(cat "$TINYPROXY_PID_FILE")
	#1: SIGHUP
	kill -1 "$pid" && echo "ok" || echo "fail"
}

stop_tinyproxy() {
	printf "killing tinyproxy..."
	pid=$(cat "$TINYPROXY_PID_FILE")
	kill "$pid"
	if test "$?" = "0" ; then
		echo " ok"
	else
		echo " error killing pid $pid"
		pgrep tinyproxy
		echo "### printing logfile"
		cat "$TINYPROXY_LOG_FILE"
		echo "### printing stderr logfile"
		cat "$TINYPROXY_STDERR_LOG"
	fi
}

provision_webserver() {
	mkdir -p "$WEBSERVER_PID_DIR"
	mkdir -p "$WEBSERVER_LOG_DIR"
}

start_webserver() {
	printf "starting web server..."
	"$WEBSERVER_BIN" --port "$WEBSERVER_PORT" --log-dir "$WEBSERVER_LOG_DIR" --pid-file "$WEBSERVER_PID_FILE"
	echo " done. listening on $WEBSERVER_IP:$WEBSERVER_PORT"
}

stop_webserver() {
	printf  "killing webserver..."
	kill "$(cat "$WEBSERVER_PID_FILE")"
	if test "$?" = "0" ; then
		echo " ok"
	else
		echo " error"
    fi
}

wait_for_some_seconds() {
	seconds=$1
	if test "$seconds" = "" ; then
		seconds=1
	fi

	printf 'waiting for %s seconds.' "$seconds"

	for COUNT in $(seq 1 "$seconds") ; do
		sleep 1
		printf ' %s ' "$COUNT"
	done
	echo ' done'
}

run_basic_webclient_request() {
	"$WEBCLIENT_BIN" "$@" > "$WEBCLIENT_LOG" 2>&1
	WEBCLIENT_EXIT_CODE=$?
	if test "$WEBCLIENT_EXIT_CODE" = "0" ; then
		echo " ok"
	else
		echo "ERROR: $WEBCLIENT_EXIT_CODE"
		echo "webclient output:"
		cat "$WEBCLIENT_LOG"
		echo "######################################"
	fi

	return $WEBCLIENT_EXIT_CODE
}

run_failure_webclient_request() {
	ec=$1
	expected_error=$(($1 - 399))
	shift
	"$WEBCLIENT_BIN" "$@" > "$WEBCLIENT_LOG" 2>&1
	WEBCLIENT_EXIT_CODE=$?
	if test "$WEBCLIENT_EXIT_CODE" = "$expected_error" ; then
		echo " ok, got expected error code $ec"
		return 0
	else
		echo "ERROR: $WEBCLIENT_EXIT_CODE"
		echo "webclient output:"
		cat "$WEBCLIENT_LOG"
		echo "######################################"
	fi

	return 1
}

# "main"

provision_initial
provision_tinyproxy
provision_webserver

start_webserver
start_tinyproxy

wait_for_some_seconds 1

FAILED=0

basic_test() {
printf "checking direct connection to web server..."
run_basic_webclient_request "$WEBSERVER_IP:$WEBSERVER_PORT" /
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "testing connection through tinyproxy..."
run_basic_webclient_request "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT/"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "requesting statspage via stathost url..."
run_basic_webclient_request "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$TINYPROXY_STATHOST_IP"
test "$?" = "0" || FAILED=$((FAILED + 1))
}

ext_test() {
printf "checking bogus request..."
run_failure_webclient_request 400 --method="BIG FART" "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "checking negative Content-Length..."
run_failure_webclient_request 400 --method=POST --header="Content-Length: -2" "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT/"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "checking negative Content-Length with chunked transfer encoding..."
run_failure_webclient_request 400 --method=POST --header="Content-Length: -1" --header="Transfer-Encoding: chunked" "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT/"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "testing connection to filtered domain..."
run_failure_webclient_request 403 "$TINYPROXY_IP:$TINYPROXY_PORT" "http://badgoy.google-analytics.com/"
test "$?" = "0" || FAILED=$((FAILED + 1))

# continuation lines must not let a single header field grow without
# bound (each line alone is within the line length limit).
printf "rejecting an oversized folded header field..."
fold_status=$(perl -MIO::Socket::INET -e '
	my $s = IO::Socket::INET->new(PeerAddr => $ARGV[0]) or exit 1;
	print $s "GET http://$ARGV[1]/ HTTP/1.1\r\n"
		. "Host: $ARGV[1]\r\nX-Folded: a\r\n"
		. (" " . ("a" x 60000) . "\r\n") x 4
		. "\r\n";
	$SIG{ALRM} = sub { print "timeout\n"; exit 0 };
	alarm 5;
	my $l = <$s>;
	print defined $l && $l =~ m{^HTTP/1\.\d (\d{3})} ? "$1\n" : "none\n";
	' "$TINYPROXY_IP:$TINYPROXY_PORT" "$WEBSERVER_IP:$WEBSERVER_PORT")
if test "$fold_status" = "400"; then
	echo " ok, got expected error code 400"
else
	echo " ERROR: got $fold_status"
	FAILED=$((FAILED + 1))
fi

printf "replacing tabs in folded header fields..."
fold_status=$(perl -MIO::Socket::INET -e '
	my $s = IO::Socket::INET->new(PeerAddr => $ARGV[0]) or exit 1;
	print $s "GET http://$ARGV[1]/ HTTP/1.1\r\n"
		. "Host: $ARGV[1]\r\nX-Folded-Tab: marker\r\n"
		. "\tcontinued\r\n\r\n";
	$SIG{ALRM} = sub { print "timeout\n"; exit 0 };
	alarm 5;
	my $l = <$s>;
	print defined $l && $l =~ m{^HTTP/1\.\d (\d{3})} ? "$1\n" : "none\n";
	' "$TINYPROXY_IP:$TINYPROXY_PORT" "$WEBSERVER_IP:$WEBSERVER_PORT")
folded_header=$(grep -F "x-folded-tab: marker" \
	"$WEBSERVER_LOG_DIR/webserver.error_log" | tail -n 1)
if test "$fold_status" = "200" && test -n "$folded_header" \
	&& ! printf "%s" "$folded_header" | grep -q "$(printf '\t')"; then
	echo " ok, forwarded without tabs"
else
	echo " ERROR: got status $fold_status or folded tabs in forwarded header"
	FAILED=$((FAILED + 1))
fi

printf "requesting connect method to denied port..."
run_failure_webclient_request 403 --method=CONNECT "$TINYPROXY_IP:$TINYPROXY_PORT" "localhost:12345"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "testing unavailable backend..."
run_failure_webclient_request 502 "$TINYPROXY_IP:$TINYPROXY_PORT" "http://bogus.invalid"
test "$?" = "0" || FAILED=$((FAILED + 1))

# a request rejected because of its Transfer-Encoding must get the 400
# right away, also when it carries a Content-Length body.
printf "rejecting non-final chunked coding with a request body..."
te_status=$(perl -MIO::Socket::INET -e '
	my $s = IO::Socket::INET->new(PeerAddr => $ARGV[0]) or exit 1;
	print $s "POST http://$ARGV[1]/ HTTP/1.1\r\n"
		. "Host: $ARGV[1]\r\n"
		. "Transfer-Encoding: chunked, gzip\r\n"
		. "Content-Length: 5\r\n\r\nhello";
	$SIG{ALRM} = sub { print "timeout\n"; exit 0 };
	alarm 5;
	my $l = <$s>;
	print defined $l && $l =~ m{^HTTP/1\.\d (\d{3})} ? "$1\n" : "none\n";
	' "$TINYPROXY_IP:$TINYPROXY_PORT" "$WEBSERVER_IP:$WEBSERVER_PORT")
if test "$te_status" = "400"; then
	echo " ok, got expected error code 400"
else
	echo " ERROR: got $te_status"
	FAILED=$((FAILED + 1))
fi

printf "checking negative upstream Content-Length..."
run_failure_webclient_request 502 "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT/negative-content-length"
test "$?" = "0" || FAILED=$((FAILED + 1))

}

upstream_test() {
	method=$1
	target=$2
	host=$3
	auth=$4
	mode=${5:-normal}
	if test "$mode" = upgrade; then
		set -- --header='Connection: upgrade' --header='Upgrade: websocket'
	else
		set --
	fi
	printf 'testing upstream %s %s...' "$method" "$target"
	if ! run_basic_webclient_request --method="$method" "$@" "$TINYPROXY_IP:$TINYPROXY_PORT" "$target"; then
		FAILED=$((FAILED + 1))
		return
	fi
	# The test web server echoes the request received from the upstream connection.
	if ! tr -d '\r' < "$WEBCLIENT_LOG" | grep -Fxq "Method:  $method" ||
	   ! tr -d '\r' < "$WEBCLIENT_LOG" | grep -Fxq "Object:  $target" ||
	   ! tr -d '\r' < "$WEBCLIENT_LOG" | grep -Fxq "host: $host"; then
		echo "ERROR: incorrect upstream request target or Host header"
		FAILED=$((FAILED + 1))
	fi
	if test "$auth" = yes; then
		if ! tr -d '\r' < "$WEBCLIENT_LOG" | grep -Fxq 'proxy-authorization: Basic dXNlcjpwYXNz'; then
			echo "ERROR: missing upstream authentication"
			FAILED=$((FAILED + 1))
		fi
	elif grep -Fiq 'proxy-authorization:' "$WEBCLIENT_LOG"; then
		echo "ERROR: unexpected upstream authentication"
		FAILED=$((FAILED + 1))
	fi
	if test "$mode" = upgrade; then
		if ! tr -d '\r' < "$WEBCLIENT_LOG" | grep -Fixq 'connection: upgrade' ||
		   ! tr -d '\r' < "$WEBCLIENT_LOG" | grep -Fxq 'upgrade: websocket' ||
		   grep -Fiq 'connection: close' "$WEBCLIENT_LOG"; then
			echo "ERROR: upstream upgrade headers were not preserved"
			FAILED=$((FAILED + 1))
		fi
	fi
}

trailing_dot_test() {
printf "testing filtered domain with a trailing dot..."
run_failure_webclient_request 403 "$TINYPROXY_IP:$TINYPROXY_PORT" "http://badgoy.google-analytics.com./"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "testing filtered domain with a trailing dot via CONNECT..."
run_failure_webclient_request 403 --method=CONNECT "$TINYPROXY_IP:$TINYPROXY_PORT" "badgoy.google-analytics.com.:443"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "testing upstream rule for a domain with a trailing dot..."
run_failure_webclient_request 502 "$TINYPROXY_IP:$TINYPROXY_PORT" "http://bogus.invalid."
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "testing upstream rule written with a trailing dot..."
run_failure_webclient_request 502 "$TINYPROXY_IP:$TINYPROXY_PORT" "http://fqdn-rule.test/"
test "$?" = "0" || FAILED=$((FAILED + 1))
}

basic_test
reload_config
basic_test
ext_test
trailing_dot_test
upstream_test GET 'http://[::1]:80/' '[::1]' yes
upstream_test GET 'http://[::1]:8080/test' '[::1]:8080' yes
upstream_test GET 'http://[2001:db8::1]:80/' '[2001:db8::1]' no
upstream_test GET 'http://192.0.2.1:80/' '192.0.2.1' yes
upstream_test GET 'http://upstream.example.invalid:80/' 'upstream.example.invalid' yes
upstream_test CONNECT '[::1]:443' '[::1]' yes
upstream_test CONNECT '[::1]:563' '[::1]:563' yes
upstream_test CONNECT '[2001:db8::1]:443' '[2001:db8::1]' no
upstream_test GET 'http://[2001:0db8:ffff:ffff:ffff:ffff:255.255.255.255]:65535/test' '[2001:0db8:ffff:ffff:ffff:ffff:255.255.255.255]:65535' no
upstream_test CONNECT '[2001:0db8:ffff:ffff:ffff:ffff:255.255.255.255]:563' '[2001:0db8:ffff:ffff:ffff:ffff:255.255.255.255]:563' no
# Preserve the upstream Upgrade path while sharing host/auth formatting.
upstream_test GET 'http://[::1]:80/upgrade' '[::1]' yes upgrade
upstream_test GET 'http://[2001:db8::1]:80/upgrade' '[2001:db8::1]' no upgrade
upstream_test GET 'http://192.0.2.1:80/upgrade' '192.0.2.1' yes upgrade

# Regression test based on PR #679 by Mansur Akhmadi.
printf "checking early response to Expect: 100-continue..."
result=$(perl -MIO::Socket::INET -e '
	my ($proxy, $server) = @ARGV;
	my ($proxy_host, $proxy_port) = split /:/, $proxy;
	my ($server_host, $server_port) = split /:/, $server;
	$SIG{PIPE} = "IGNORE";
	my $l = IO::Socket::INET->new(LocalAddr => $server_host,
		LocalPort => $server_port, Listen => 1,
		ReuseAddr => 1) or die "listen: $!";
	sub headers {
		my ($s, $h) = (shift, "");
		while (defined(my $line = <$s>)) {
			$h .= $line;
			last if $line eq "\r\n";
		}
		return $h;
	}
	sub read_exact {
		my ($s, $size) = @_;
		my $data = "";
		while (length($data) < $size) {
			my $count = read $s, my $part, $size - length($data);
			last unless defined($count) && $count > 0;
			$data .= $part;
		}
		return $data;
	}
	my $pid = fork;
	if (!$pid) {
		alarm 10;
		my $c = $l->accept;
		$c->autoflush(1);
		headers($c);
		print $c "HTTP/1.1 401 Unauthorized\r\nContent-Length: 4\r\n\r\nbody";
		close $c;
		exit 0;
	}
	close $l;
	$SIG{ALRM} = sub { print "timeout\n"; kill 9, $pid; exit 0 };
	alarm 10;
	my $s = IO::Socket::INET->new(PeerAddr => $proxy_host,
		PeerPort => $proxy_port) or die "connect: $!";
	$s->autoflush(1);
	print $s "POST http://$server/ HTTP/1.1\r\nHost: $server\r\n"
		. "Expect: 100-continue\r\n"
		. "Content-Length: 5\r\n\r\n";
	my $h = headers($s);
	my $body = read_exact($s, 4);
	waitpid $pid, 0;
	print $h =~ m{^HTTP/1\.\d (\d+) } ? "$1 $body " : "no response ";
	print $h =~ /^Via:/mi ? "via\n" : "no-via\n";
	' "$TINYPROXY_IP:$TINYPROXY_PORT" "$WEBSERVER_IP:32127" \
	2>> "$TINYPROXY_STDERR_LOG")
if test "$result" = "401 body via"; then
	echo " ok"
else
	echo " ERROR: got '$result', expected '401 body via'"
	FAILED=$((FAILED + 1))
fi

auth_test() {
printf '\nBasicAuth test-user test-password\n' >> "$TINYPROXY_CONF_FILE"
reload_config
wait_for_some_seconds 1

auth_failures_before=$(grep -c 'Failed auth attempt' "$TINYPROXY_LOG_FILE")
auth_required_before=$(grep -c 'Authentication required' "$TINYPROXY_LOG_FILE")

printf "checking proxy authentication challenge..."
run_failure_webclient_request 407 "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT/"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "checking stats authentication challenge..."
run_failure_webclient_request 401 --header="Host: $TINYPROXY_STATHOST_IP" "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$TINYPROXY_STATHOST_IP/"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "checking challenges are logged separately from failures..."
auth_failures_after=$(grep -c 'Failed auth attempt' "$TINYPROXY_LOG_FILE")
auth_required_after=$(grep -c 'Authentication required' "$TINYPROXY_LOG_FILE")
if test "$auth_failures_after" -eq "$auth_failures_before" &&
   test "$auth_required_after" -eq "$((auth_required_before + 2))"; then
	echo " ok"
else
	echo " ERROR"
	FAILED=$((FAILED + 1))
fi

printf "checking invalid proxy credentials..."
run_failure_webclient_request 407 --header="Proxy-Authorization: Basic dGVzdC11c2VyOndyb25n" "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT/"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "checking valid proxy credentials..."
run_basic_webclient_request --header="Proxy-Authorization: Basic dGVzdC11c2VyOnRlc3QtcGFzc3dvcmQ=" "$TINYPROXY_IP:$TINYPROXY_PORT" "http://$WEBSERVER_IP:$WEBSERVER_PORT/"
test "$?" = "0" || FAILED=$((FAILED + 1))

printf "checking only invalid credentials are logged as a failure..."
auth_failures_after=$(grep -c 'Failed auth attempt' "$TINYPROXY_LOG_FILE")
if test "$auth_failures_after" -eq "$((auth_failures_before + 1))"; then
	echo " ok"
else
	echo " ERROR"
	FAILED=$((FAILED + 1))
fi
}

auth_test

# A SOCKS upstream that cannot reach the host must produce a 502 error
# page instead of an empty reply.
socks_failure_test() {
SF_PORT=12324
SF_SOCKS_PORT=32125
SF_CONF_FILE=$TINYPROXY_CONF_DIR/socks-failure.conf
SF_LOG_FILE=$TINYPROXY_LOG_DIR/socks-failure.log
SF_PID_FILE=$TINYPROXY_PID_DIR/socks-failure.pid

printf "checking error page for a failing SOCKS upstream..."
if ! "$TINYPROXY_BIN" -h | grep -q 'Upstream proxy support'; then
	echo " skipped (no upstream proxy support)"
	return 0
fi

cat > "$SF_CONF_FILE" <<EOF
User $TINYPROXY_USER
Port $SF_PORT
Listen $TINYPROXY_IP
Timeout 600
MaxClients 100
Logfile "$SF_LOG_FILE"
PidFile "$SF_PID_FILE"
LogLevel Info
Upstream socks5 $WEBSERVER_IP:$SF_SOCKS_PORT
EOF

$VALGRIND "$TINYPROXY_BIN" -c "$SF_CONF_FILE" 2>> "$TINYPROXY_STDERR_LOG"
sleep 1
# a SOCKS5 server that answers the CONNECT with "host unreachable"
if perl -MIO::Socket::INET -e '
	my ($proxy, $socks) = @ARGV;
	alarm 30;
	my $l = IO::Socket::INET->new(LocalAddr => $socks, Listen => 1,
				      ReuseAddr => 1) or die "listen: $!";
	my $c = IO::Socket::INET->new(PeerAddr => $proxy) or die "connect: $!";
	print $c "GET http://unreachable.invalid/ HTTP/1.1\r\n",
		 "Host: unreachable.invalid\r\n\r\n";
	my $s = $l->accept or die "accept: $!";
	# sysread and syswrite may transfer fewer bytes than asked for
	sub read_exact {
		my ($fh, $n) = @_;
		my $buf = "";
		while (length($buf) < $n) {
			my $part;
			my $got = sysread($fh, $part, $n - length($buf));
			die "short read from tinyproxy\n" unless $got;
			$buf .= $part;
		}
		return $buf;
	}
	sub write_all {
		my ($fh, $buf) = @_;
		while (length $buf) {
			my $n = syswrite($fh, $buf);
			die "write: $!\n" unless defined $n;
			substr($buf, 0, $n) = "";
		}
	}
	# greeting: version, number of methods, methods
	my ($ver, $nmethods) = unpack "CC", read_exact($s, 2);
	die "not SOCKS5\n" unless $ver == 5;
	read_exact($s, $nmethods);
	write_all($s, "\x05\x00");
	# request: version, command, reserved, address type, then the
	# length-prefixed host name and the port
	my ($rver, $cmd, $rsv, $atyp) = unpack "C4", read_exact($s, 4);
	die "unexpected SOCKS request\n" unless $rver == 5 && $cmd == 1 && $atyp == 3;
	read_exact($s, unpack("C", read_exact($s, 1)) + 2);
	write_all($s, "\x05\x04\x00\x01" . "\x00" x 6);
	close $s;
	my $reply = join "", <$c>;
	exit($reply =~ m{^HTTP/1\.1 502 } && $reply =~ /host unreachable/ ? 0 : 1);
	' "$TINYPROXY_IP:$SF_PORT" "$WEBSERVER_IP:$SF_SOCKS_PORT" \
	2>> "$TINYPROXY_STDERR_LOG"; then
	echo " ok"
else
	echo " ERROR"
	FAILED=$((FAILED + 1))
fi
kill "$(cat "$SF_PID_FILE")"
}

socks_failure_test

# When accept() fails because the process is out of file descriptors,
# tinyproxy must back off instead of retrying in a busy loop that logs
# the error thousands of times per second.
fd_exhaustion_test() {
FDX_PORT=12322
FDX_CONF_FILE=$TINYPROXY_CONF_DIR/fd-exhaustion.conf
FDX_LOG_FILE=$TINYPROXY_LOG_DIR/fd-exhaustion.log
FDX_PID_FILE=$TINYPROXY_PID_DIR/fd-exhaustion.pid

cat > "$FDX_CONF_FILE" <<EOF
User $TINYPROXY_USER
Port $FDX_PORT
Listen $TINYPROXY_IP
Timeout 600
MaxClients 100
Logfile "$FDX_LOG_FILE"
PidFile "$FDX_PID_FILE"
LogLevel Info
EOF

printf "checking accept() back-off when out of file descriptors..."
# "ulimit -n" is not POSIX, but the shells we run the tests with support it;
# skip the check where it does not work.
# shellcheck disable=SC3045
if ! (ulimit -n 32) 2>/dev/null; then
	echo " skipped (ulimit -n not supported)"
	return 0
fi
# low descriptor limit, so idle clients exhaust it long before MaxClients
# shellcheck disable=SC3045
(ulimit -n 32 && "$TINYPROXY_BIN" -c "$FDX_CONF_FILE" 2>> "$TINYPROXY_STDERR_LOG")
sleep 1
perl -MIO::Socket::INET -e '
	my @s;
	for (1..60) {
		my $c = IO::Socket::INET->new(PeerAddr => $ARGV[0]) or last;
		push @s, $c;
	}
	sleep 2;' "$TINYPROXY_IP:$FDX_PORT"
kill "$(cat "$FDX_PID_FILE")"

accept_errors=$(grep -c 'Accept returned an error' "$FDX_LOG_FILE")
# without back-off this is in the thousands within two seconds
if test "$accept_errors" -ge 1 && test "$accept_errors" -le 10; then
	echo " ok"
else
	echo " ERROR: $accept_errors accept errors logged"
	FAILED=$((FAILED + 1))
fi
}

fd_exhaustion_test

echo "$FAILED errors"

if test "$TINYPROXY_TESTS_WAIT" = "yes"; then
	echo "You can continue using the webserver and tinyproxy."
	 rintf "hit <enter> to stop the servers and exit: "
	read -r READ
    echo "$READ" > /dev/null
fi

stop_tinyproxy
stop_webserver

echo "done"

exit $FAILED
