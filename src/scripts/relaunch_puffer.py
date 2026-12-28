#!/usr/bin/env python3

"""Relaunch all of Puffer, in order: forwarders on tv-nuc, file receivers on
puffer, pipelines on the transcoders, then the media servers on puffer.

Run on puffer:
    ./relaunch_puffer.py                 # full restart, users get the stream
    ./relaunch_puffer.py --maintenance   # users get the maintenance message
    ./relaunch_puffer.py --no-servers    # media servers left down entirely
    ./relaunch_puffer.py --dry-run       # print every command, run nothing

Every command is echoed before it runs. Each component is started in the
screen session it normally lives in, so `screen -r <name>` still works.
"""

import argparse
import subprocess
import sys
import time

SRC = '/home/puffer/puffer/src'
MEDIA_DIR = '/dev/shm/media'

FORWARDER_HOST = 'tv-nuc.stanford.edu'
PUFFER_IP = '171.64.65.88'

# One entry per transcoder, holding everything that has to agree about it:
# the screen session on tv-nuc that forwards its channels, the channels
# themselves (must match the `channels:` list in that host's settings.yml),
# and the file receiver on puffer that takes its output.
GROUPS = [
    {'host': 'puffer2.stanford.edu', 'ip': '171.64.65.117',
     'screen': 'puffer2', 'channels': ['kron', 'nbc', 'fox'],
     'receiver_screen': 'file-receiver2', 'port': 61002,
     'staging': MEDIA_DIR + '/tmp2/'},
    {'host': 'puffer3.stanford.edu', 'ip': '171.64.65.140',
     'screen': 'puffer3', 'channels': ['kpyx', 'abc'],
     'receiver_screen': 'file-receiver3', 'port': 61003,
     'staging': MEDIA_DIR + '/tmp3/'},
    {'host': 'puffer4.stanford.edu', 'ip': '171.64.65.144',
     'screen': 'puffer4', 'channels': ['cbs', 'pbs'],
     'receiver_screen': 'file-receiver4', 'port': 61004,
     'staging': MEDIA_DIR + '/tmp4/'},
]

TOTAL_CHANNELS = sum(len(g['channels']) for g in GROUPS)

DRY_RUN = False


def run(host, script, check=True, quiet=False):
    """Run a bash script locally (host=None) or over ssh, echoing every line."""
    label = host.split('.')[0] if host else 'puffer'
    if not quiet:
        for line in script.strip().splitlines():
            if line.strip():
                print('    {}$ {}'.format(label, line.strip()))

    if DRY_RUN:
        return ''

    if host is None:
        argv = ['bash', '-s']
    else:
        argv = ['ssh', '-o', 'BatchMode=yes', '-o', 'ConnectTimeout=10',
                host, 'bash -s']

    proc = subprocess.run(argv, input=script, capture_output=True, text=True)
    if check and proc.returncode != 0:
        sys.exit('error on {}:\n{}'.format(label, proc.stderr))
    return proc.stdout.strip()


def wait_for(host, command, ok, goal, timeout=60, stop_reason=None):
    """Re-run command once a second until ok(its integer output) holds.

    Replaces sleeping a fixed time and hoping: this returns as soon as the
    thing is actually up, and still fails loudly if it never comes up.
    stop_reason() returns why waiting is pointless, so that a process that
    has already died is reported as that, not as a timeout."""
    label = host.split('.')[0] if host else 'puffer'
    print('    {}$ {}'.format(label, command))
    print('      polling until {} (timeout {} s)'.format(goal, timeout))

    if DRY_RUN:
        return 0

    start = time.time()
    deadline = start + timeout
    reported = 0

    while True:
        value = int(run(host, command, quiet=True) or 0)
        if ok(value):
            return value

        reason = stop_reason() if stop_reason else None
        if reason:
            sys.exit('stopped waiting for {} (currently {}): {}'
                     .format(goal, value, reason))

        if time.time() >= deadline:
            sys.exit('timed out after {} s waiting for {} (last: {})'
                     .format(timeout, goal, value))

        waited = int(time.time() - start)
        if waited - reported >= 15:
            print('      ... {} s, currently {}'.format(waited, value))
            reported = waited
        time.sleep(1)


def screen_tail(session, lines=12):
    """The last output in a screen session, to show why something there died."""
    path = '/tmp/relaunch_{}.scroll'.format(session)
    run(None, 'screen -S {} -X hardcopy -h {} >/dev/null 2>&1 || true'
        .format(session, path), quiet=True)
    out = run(None, "grep -v '^$' {} 2>/dev/null | tail -{} || true"
              .format(path, lines), quiet=True)
    return '\n'.join('      | ' + l for l in out.splitlines()) or '      | (empty)'


def screen_run(host, session, command):
    """Type a command into a screen session, creating the session if needed.

    $'\003' is Ctrl-C and $'\025' is Ctrl-U: interrupt anything still running,
    then wipe any half-typed line, so our command lands on an empty prompt.
    Without this a leftover line gets our command appended to it.

    Ctrl-C is a signal character and this tty is -noflsh, so in principle it
    can discard the input queued behind it; Ctrl-U is only an editing
    character and cannot. Measured at 0/20 losses even with no delay (each
    stuff is a separate socket round-trip, which spaces them out anyway), but
    the sleeps are a courtesy, not the guarantee: what actually makes this
    safe is that every caller verifies the process came up afterwards, and
    the script is re-runnable because it stops everything first."""
    run(host, r"""
screen -S {s} -X select . >/dev/null 2>&1 || screen -dmS {s}
sleep 0.5
screen -S {s} -X stuff $'\003' ; sleep 1
screen -S {s} -X stuff $'\025' ; sleep 0.3
screen -S {s} -X stuff $'{c}\n'
""".format(s=session, c=command))


def check_settings():
    """Each transcoder's settings.yml must list exactly its own channels and
    point remote_media_server at the receiver we start for it. The wiki calls
    this out as the thing that silently breaks a channel."""
    print('\n== checking settings.yml on each transcoder ==')
    reader = ("python3 - <<'EOF'\n"
              "import yaml\n"
              "s = yaml.safe_load(open('%s/settings.yml'))\n"
              "r = s.get('remote_media_server') or {}\n"
              "print(' '.join(sorted(s['channels'])), r.get('host'), "
              "r.get('port'))\n"
              "EOF" % SRC)

    for group in GROUPS:
        name = group['host'].split('.')[0]
        out = run(group['host'], reader)
        if DRY_RUN:
            continue

        fields = out.split()
        channels, host, port = fields[:-2], fields[-2], fields[-1]
        want = sorted(group['channels'])

        if channels != want:
            sys.exit('{}: settings.yml has channels {}, expected {}'
                     .format(name, channels, want))
        if host != PUFFER_IP or port != str(group['port']):
            sys.exit('{}: remote_media_server is {}:{}, expected {}:{}'
                     .format(name, host, port, PUFFER_IP, group['port']))
        print('  -> {}: {} -> {}:{}'
              .format(name, ' '.join(channels), host, port))


def stop_everything():
    """Stop every component. The [x] brackets keep pkill from matching the
    ssh command line that carries the pkill itself."""
    print('\n== stopping media servers and file receivers on puffer ==')
    run(None, 'pkill -f "[r]un_servers" ; pkill -f "[f]ile_receiver" ; true')

    print('\n== stopping pipelines on the transcoders ==')
    for group in GROUPS:
        run(group['host'], 'pkill -INT -f "[r]un_pipeline" ; sleep 3 ; '
                           'pkill -f "[r]un_pipeline" ; true')

    # killing the script is enough: udp_to_tcp exits with its parent
    print('\n== stopping forwarders on {} =='.format(FORWARDER_HOST))
    run(FORWARDER_HOST, 'pkill -f "[r]un_udp_to_tcp" ; sleep 2 ; '
                        'pkill -f "[u]dp_to_tcp" ; true')

    wait_for(FORWARDER_HOST, 'pgrep -cf "[u]dp_to_tcp" || true',
             lambda v: v == 0, 'every forwarder to exit', timeout=30)


def start_receivers():
    """First: nothing downstream may produce output before these are up, or
    file_sender spends its retry budget on a receiver that is not there."""
    print('\n== starting file receivers on puffer ==')
    run(None, 'rm -rf {}'.format(MEDIA_DIR))

    for group in GROUPS:
        # file_receiver creates its own staging directory on first write
        screen_run(None, group['receiver_screen'],
                   'cd {}/forwarder && ./file_receiver {} {} {} '
                   '> conn-{}.log'
                   .format(SRC, group['port'], group['staging'],
                           group['ip'], group['port']))

    n = wait_for(None, 'ss -tln | grep -cE ":610(02|03|04)" || true',
                 lambda v: v == len(GROUPS),
                 '{} file receivers listening'.format(len(GROUPS)))
    print('  -> {} file receivers listening'.format(n))


def start_group(group, channels_so_far):
    """Start one transcoder's forwarder, then its pipeline straight away.

    The forwarder buffers incoming UDP from the moment it binds, with nowhere
    to send it until its decoder connects, so the gap between these two is
    dead air the decoder has to resync through. Keep it short."""
    name = group['host'].split('.')[0]
    print('\n== starting {} ({}) =='.format(name, ' '.join(group['channels'])))

    screen_run(FORWARDER_HOST, group['screen'],
               'cd {}/scripts && ./run_udp_to_tcp.py {}'
               .format(SRC, ' '.join(group['channels'])))

    expected = channels_so_far + len(group['channels'])
    n = wait_for(FORWARDER_HOST, 'ss -tln | grep -cE ":6000[1-8]" || true',
                 lambda v: v == expected,
                 '{} forwarders listening'.format(expected))
    print('  -> {} forwarder(s) listening'.format(n))

    # run_pipeline aborts if a channel's output directory already exists
    screen_run(group['host'], 'pipeline',
               'cd {}/wrappers && rm -rf {} ; ./run_pipeline ../settings.yml'
               .format(SRC, MEDIA_DIR))
    return expected


def verify_decoders():
    print('\n== waiting for decoders to connect ==')
    for group in GROUPS:
        want = len(group['channels'])
        name = group['host'].split('.')[0]
        n = wait_for(group['host'], 'pgrep -cf "[a]tsc/decoder" || true',
                     lambda v, w=want: v == w,
                     '{} decoders on {}'.format(want, name))
        print('  -> {}: {}/{} decoder(s)'.format(name, n, want))


def expected_server_count():
    """How many media servers settings.yml asks for."""
    # read it here rather than through run(), which reports nothing on a dry
    # run and would make the dry run claim we expect zero servers
    import yaml
    with open(SRC + '/settings.yml') as f:
        return sum(e['num_servers'] for e in yaml.safe_load(f)['experiments'])


def start_media_servers(maintenance):
    flag = ' --maintenance' if maintenance else ''
    print('\n== starting media servers on puffer{} =='
          .format(' (maintenance mode)' if maintenance else ''))
    screen_run(None, 'media-server',
               'cd {}/media-server && ./run_servers ../settings.yml{}'
               .format(SRC, flag))

    name = 'maintenance_server' if maintenance else 'ws_media_server'
    want = expected_server_count()
    pattern = '[{}]{}'.format(name[0], name[1:])
    parent = 'pgrep -cf "[r]un_servers" || true'

    # run_servers must be up before its absence can mean anything
    wait_for(None, parent, lambda v: v >= 1, 'run_servers to start', timeout=60)

    # run_servers aborts the whole fleet if any one server dies, so stop as
    # soon as it is gone instead of waiting out the timeout on a count of 0
    def parent_died():
        if int(run(None, parent, quiet=True) or 0) >= 1:
            return None
        return ('run_servers exited; last output in the media-server screen:\n'
                + screen_tail('media-server'))

    # every server must come up, not merely one of them: ws_media_server dies
    # on startup if inotify instances run out, and run_servers keeps respawning
    # run_servers connects to the remote postgres and registers every
    # experiment before it forks a single server, so expect a long silence
    wait_for(None, 'pgrep -cf "{}" || true'.format(pattern),
             lambda v: v == want, '{} {} processes'.format(want, name),
             timeout=300, stop_reason=parent_died)

    # and they must stay up: a crash-respawn loop holds the count but churns
    # the PIDs, which a count alone cannot see
    first = run(None, 'pgrep -f "{}" | sort'.format(pattern), quiet=True)
    print('  -> {} {} up; checking they are stable'.format(want, name))
    time.sleep(5)
    second = run(None, 'pgrep -f "{}" | sort'.format(pattern), quiet=True)

    if first != second:
        sys.exit('{} did not stay up: PIDs changed within 5 s. Last output in '
                 'the media-server screen:\n{}'
                 .format(name, screen_tail('media-server')))
    print('  -> {} stable'.format(name))


def verify_media_flowing():
    """Media is flowing only if new files keep landing on puffer."""
    # this proves the pipeline works; it says nothing about the media
    # servers, which are checked separately in start_media_servers()
    print('\n== verifying media is arriving on puffer ==')
    count = 'find {} -type f | wc -l'.format(MEDIA_DIR)

    before = int(run(None, count) or 0)
    want = before + 50  # a single new file could be a leftover write
    after = wait_for(None, count, lambda v: v >= want,
                     '50+ new files under {}'.format(MEDIA_DIR))
    print('  -> {} new files'.format(after - before))

    channels = run(None, 'ls {} | grep -v tmp || true'.format(MEDIA_DIR)).split()
    print('  -> channels: ' + ' '.join(channels))
    if len(channels) != TOTAL_CHANNELS:
        sys.exit('only {}/{} channels have a directory'
                 .format(len(channels), TOTAL_CHANNELS))


def main():
    global DRY_RUN

    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    group = parser.add_mutually_exclusive_group()
    group.add_argument('--maintenance', action='store_true',
                       help='serve the maintenance message instead of video')
    group.add_argument('--no-servers', action='store_true',
                       help='do not start the media servers at all')
    parser.add_argument('--dry-run', action='store_true',
                        help='print every command without running any')
    args = parser.parse_args()

    DRY_RUN = args.dry_run
    if DRY_RUN:
        print('DRY RUN: nothing below is executed')

    check_settings()

    stop_everything()
    start_receivers()

    started = 0
    for group in GROUPS:
        started = start_group(group, started)

    if not DRY_RUN:
        verify_decoders()

    if not args.no_servers:
        start_media_servers(args.maintenance)

    if DRY_RUN:
        print('\nDRY RUN complete.')
        return

    verify_media_flowing()

    print('\nPuffer is up.')
    if args.maintenance:
        print('Viewers see the maintenance message; rerun without '
              '--maintenance to serve video.')
    elif args.no_servers:
        print('Media servers are down; viewers cannot connect at all.')


if __name__ == '__main__':
    main()
