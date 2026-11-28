#!/usr/bin/perl -w

use Test::Command tests => 60;
use Test::More;

my $RE_RTT = qr/\d+(?:\.\d+)?/;

#  -n         show targets by name (-d is equivalent)
#  -O n       set the type of service (tos) flag on the ICMP packets
#  -p n       interval between ping packets to one target (in millisec)
#               (in looping and counting modes, default 1000)
#  -q         quiet (don't show per-target/per-ping results)
#  -Q n       same as -q, but show summary every n seconds

# fping -n -> test-14-internet-hosts

# fping -d -n
{
my $cmd = Test::Command->new(cmd => "fping -d -n 127.0.0.1");
$cmd->exit_is_num(1);
$cmd->stdout_is_eq("");
$cmd->stderr_is_eq("fping: use either one of -d or -n\n");
}

# fping -n -d
{
my $cmd = Test::Command->new(cmd => "fping -n -d 127.0.0.1");
$cmd->exit_is_num(1);
$cmd->stdout_is_eq("");
$cmd->stderr_is_eq("fping: use either one of -d or -n\n");
}

# fping -o
{
my $cmd = Test::Command->new(cmd => "fping -t100 -p 100 -o -c 5 8.8.8.7");
$cmd->exit_is_num(1);
$cmd->stdout_is_eq("8.8.8.7 : [0], timed out (NaN avg, 100% loss)
8.8.8.7 : [1], timed out (NaN avg, 100% loss)
8.8.8.7 : [2], timed out (NaN avg, 100% loss)
8.8.8.7 : [3], timed out (NaN avg, 100% loss)
8.8.8.7 : [4], timed out (NaN avg, 100% loss)
");
$cmd->stderr_like(qr{^\s*8\.8\.8\.7 : xmt/rcv/%loss = 5/0/100%, outage\(ms\) = 50\d\s*$});
}

# fping -O
{
my $cmd = Test::Command->new(cmd => "fping -O 2 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("127.0.0.1 is alive\n");
$cmd->stderr_is_eq("");
}

# fping -O --print-tos
{
my $cmd = Test::Command->new(cmd => "fping -O 2 --print-tos 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_like(qr{127\.0\.0\.1 is alive \(TOS \d+\)
});
$cmd->stderr_is_eq("");
}

# fping -a -O --print-tos
{
my $cmd = Test::Command->new(cmd => "fping -a -O 32 --print-tos 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_like(qr{127\.0\.0\.1 \(TOS \d+\)
});
$cmd->stderr_is_eq("");
}

# fping --print-tos
{
my $cmd = Test::Command->new(cmd => "fping --print-tos 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_like(qr{127\.0\.0\.1 is alive \(TOS 0\)
});
$cmd->stderr_is_eq("");
}

# fping --print-tos with IPv6
SKIP: {
    if($ENV{SKIP_IPV6}) {
        skip 'Skip IPv6 tests', 3;
    }
    my $cmd = Test::Command->new(cmd => "fping --print-tos ::1");
    $cmd->exit_is_num(0);
    $cmd->stdout_like(qr{::1 is alive \(TOS \d+\)\n});
    $cmd->stderr_is_eq("");
}

# fping -q
{
my $cmd = Test::Command->new(cmd => "fping -q -p 100 -c 3 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{127\.0\.0\.1 : xmt/rcv/%loss = 3/3/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
});
}

# fping -Q
SKIP: {
if($^O eq 'darwin') {
    skip 'On macOS, -Q tests are unreliable', 3;
}
my $cmd = Test::Command->new(cmd => "fping -Q 2 -p 800 -c 4 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 3/3/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
127\.0\.0\.1 : xmt/rcv/%loss = 4/4/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
});
}

# fping -Q (fractional time)
SKIP: {
if($^O eq 'darwin') {
    skip 'On macOS, -Q tests are unreliable', 3;
}
my $cmd = Test::Command->new(cmd => "fping -Q1.5 -p 600 -c 4 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 3/3/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
127\.0\.0\.1 : xmt/rcv/%loss = 4/4/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
});
}

# fping -Q (longer test to show two time stamps and reset statistics)
SKIP: {
if($^O eq 'darwin') {
    skip 'On macOS, -Q tests are unreliable', 3;
}
my $cmd = Test::Command->new(cmd => "fping -Q 2 -p 1200 -c 5 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 2/2/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 2/2/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
127\.0\.0\.1 : xmt/rcv/%loss = 5/5/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
});
}

# fping -Q n ignores unknown keywords
SKIP: {
if($^O eq 'darwin') {
    skip 'On macOS, -Q tests are unreliable', 3;
}
my $cmd = Test::Command->new(cmd => "fping -Q 1.5,not_a_keyword -p 900 -c 5 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 2/2/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 2/2/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
127\.0\.0\.1 : xmt/rcv/%loss = 5/5/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
});
}

# fping -Q n,cumulative
SKIP: {
if($^O eq 'darwin') {
    skip 'On macOS, -Q tests are unreliable', 3;
}
my $cmd = Test::Command->new(cmd => "fping -Q 1.5,cumulative -p 900 -c 5 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 2/2/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
\[\d+:\d+:\d+\]
127\.0\.0\.1 : xmt/rcv/%loss = 4/4/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
127\.0\.0\.1 : xmt/rcv/%loss = 5/5/0%, min/avg/max = $RE_RTT/$RE_RTT/$RE_RTT
});
}

# fping -Q -o
SKIP: {
if($^O eq 'darwin') {
    skip 'On macOS, -Q tests are unreliable', 3;
}
my $cmd = Test::Command->new(cmd => "fping -c4 -Q1.5 -p900 -t900 -o 8.8.8.7");
$cmd->exit_is_num(1);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{\[\d+:\d+:\d+\]
8\.8\.8\.7 : xmt/rcv/%loss = 1/0/100%, outage\(ms\) = 90\d
\[\d+:\d+:\d+\]
8\.8\.8\.7 : xmt/rcv/%loss = 2/0/100%, outage\(ms\) = 180\d
8\.8\.8\.7 : xmt/rcv/%loss = 4/0/100%, outage\(ms\) = 360\d
});
}

# fping -Q n,cumulative -o
SKIP: {
if($^O eq 'darwin') {
    skip 'On macOS, -Q tests are unreliable', 3;
}
my $cmd = Test::Command->new(cmd => "fping -c4 -Q1.5,cumulative -p900 -t900 -o 8.8.8.7");
$cmd->exit_is_num(1);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{\[\d+:\d+:\d+\]
8\.8\.8\.7 : xmt/rcv/%loss = 1/0/100%, outage\(ms\) = 90\d
\[\d+:\d+:\d+\]
8\.8\.8\.7 : xmt/rcv/%loss = 3/0/100%, outage\(ms\) = 270\d
8\.8\.8\.7 : xmt/rcv/%loss = 4/0/100%, outage\(ms\) = 360\d
});
}


# fping -O (hex)
{
my $cmd = Test::Command->new(cmd => "fping -O 0x20 --print-tos 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_like(qr{127\.0\.0\.1 is alive \(TOS 32\)}); 
$cmd->stderr_is_eq("");
}

# fping -n -A (numeric host)
{
my $cmd = Test::Command->new(cmd => "fping -n -A 127.0.0.1");
$cmd->exit_is_num(0);
$cmd->stdout_like(qr{^\S+ \(127\.0\.0\.1\) is alive\n$});
$cmd->stderr_is_eq("");
}

# fping -n (non-numeric host)
{
my $cmd = Test::Command->new(cmd => "fping -4 -n localhost");
$cmd->exit_is_num(0);
$cmd->stdout_is_eq("localhost is alive\n");
$cmd->stderr_is_eq("");
}

# fping -O (out of range > 255)
{
my $cmd = Test::Command->new(cmd => "fping -O 256 127.0.0.1");
$cmd->exit_is_num(1);
$cmd->stdout_is_eq("");
$cmd->stderr_like(qr{^Usage:});
}
