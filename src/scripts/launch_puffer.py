#!/usr/bin/env python3

"""Stop or relaunch all of Puffer: forwarders on tv-nuc, file receivers on
puffer, pipelines on the transcoders, and the media servers on puffer.

Run on puffer:
    ./launch_puffer.py --maintenance   # stop everything; viewers get the
                                       # maintenance message
    ./launch_puffer.py --relaunch      # restart everything; viewers get the
                                       # maintenance message until it is ready

Add --dry-run to print every command without running any.

Every command is echoed before it runs. Each component runs in the screen
session it normally lives in, so `screen -r <name>` still works. Stopping a
component leaves its session open at a shell prompt.
"""

import argparse
import os
import subprocess
import sys
import time

import yaml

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


def wait_for(host, command, ok, goal, timeout=60, stop_reason=None,
             required=True):
    """Re-run command once a second until ok(its integer output) holds.

    Replaces sleeping a fixed time and hoping: this returns as soon as the
    thing is actually up, and still fails loudly if it never comes up.
    stop_reason() returns why waiting is pointless, so that a process that
    has already died is reported as that, not as a timeout. If the goal is not
    required, a timeout only prints a warning."""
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
            message = ('timed out after {} s waiting for {} (last: {})'
                       .format(timeout, goal, value))
            if required:
                sys.exit(message)
            print('  WARNING: ' + message)
            return value

        waited = int(time.time() - start)
        if waited - reported >= 15:
            print('      ... {} s, currently {}'.format(waited, value))
            reported = waited
        time.sleep(1)


def screen_tail(session, lines=12):
    """The last output in a screen session, to show why something there died."""
    path = '/tmp/launch_{}.scroll'.format(session)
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


# Processes are matched by exact name (pkill -x) rather than by command line
# (pkill -f), which would also kill, e.g., an editor open on run_pipeline.cc.
# The kernel truncates process names to 15 characters.
def process_name(program):
    return program[:15]


def stop_media_servers():
    """Stop the media servers or maintenance servers, whichever are running."""
    print('\n== stopping media servers on puffer ==')
    run(None, 'pkill -x run_servers ; true')

    # the next servers share the same ports, so these must be gone first
    names = ['run_servers', 'ws_media_server', 'maintenance_server']
    wait_for(None, 'pgrep -cx "{}" || true'
             .format('|'.join(process_name(n) for n in names)),
             lambda v: v == 0, 'every media server to exit')


def stop_media():
    """Stop everything that produces media, from the pipelines to receivers."""
    print('\n== stopping pipelines on the transcoders ==')
    for group in GROUPS:
        run(group['host'], 'pkill -INT -x run_pipeline ; true')
    for group in GROUPS:
        # binaries must not be rebuilt while anything here still runs them
        wait_for(group['host'],
                 'pgrep -cx "run_pipeline|notifier|decoder" || true',
                 lambda v: v == 0, 'the pipeline to exit')

    # killing the script is enough: udp_to_tcp exits with its parent
    print('\n== stopping forwarders on {} =='.format(FORWARDER_HOST))
    run(FORWARDER_HOST, 'pkill -f "python3 .*[r]un_udp_to_tcp" ; sleep 2 ; '
                        'pkill -x udp_to_tcp ; true')
    wait_for(FORWARDER_HOST, 'pgrep -cx udp_to_tcp || true',
             lambda v: v == 0, 'every forwarder to exit', timeout=30)

    print('\n== stopping file receivers on puffer ==')
    run(None, 'pkill -x file_receiver ; true')
    wait_for(None, 'pgrep -cx file_receiver || true',
             lambda v: v == 0, 'every file receiver to exit', timeout=30)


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
        n = wait_for(group['host'], 'pgrep -cx decoder || true',
                     lambda v, w=want: v == w,
                     '{} decoders on {}'.format(want, name))
        print('  -> {}: {}/{} decoder(s)'.format(name, n, want))


def load_settings():
    # read it here rather than through run(), which returns nothing on a dry run
    with open(SRC + '/settings.yml') as f:
        return yaml.safe_load(f)


def expected_server_count():
    """How many media servers settings.yml asks for."""
    return sum(e['num_servers'] for e in load_settings()['experiments'])


def expected_media_dirs():
    """The directories that a media server needs for every channel."""
    configs = load_settings()['channel_configs']
    dirs = []

    for channel in (c for g in GROUPS for c in g['channels']):
        formats = ['{}-{}'.format(resolution, crf)
                   for resolution, crfs in configs[channel]['video'].items()
                   for crf in crfs]
        for name in (formats + [f + '-ssim' for f in formats]
                     + configs[channel]['audio']):
            dirs.append('{}/{}/ready/{}'.format(MEDIA_DIR, channel, name))

    return dirs


def start_media_servers(maintenance):
    flag = ' --maintenance' if maintenance else ''
    print('\n== starting media servers on puffer{} =='
          .format(' (maintenance mode)' if maintenance else ''))
    screen_run(None, 'media-server',
               'cd {}/media-server && ./run_servers ../settings.yml{}'
               .format(SRC, flag))

    name = 'maintenance_server' if maintenance else 'ws_media_server'
    want = expected_server_count()
    parent = 'pgrep -cx run_servers || true'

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
    wait_for(None, 'pgrep -cx {} || true'.format(process_name(name)),
             lambda v: v == want, '{} {} processes'.format(want, name),
             timeout=300, stop_reason=parent_died)

    # and they must stay up: a crash-respawn loop holds the count but churns
    # the PIDs, which a count alone cannot see
    pids = 'pgrep -x {} | sort'.format(process_name(name))
    first = run(None, pids, quiet=True)
    print('  -> {} {} up; checking they are stable'.format(want, name))
    if not DRY_RUN:
        time.sleep(5)
    second = run(None, pids, quiet=True)

    if first != second:
        sys.exit('{} did not stay up: PIDs changed within 5 s. Last output in '
                 'the media-server screen:\n{}'
                 .format(name, screen_tail('media-server')))
    print('  -> {} stable'.format(name))


def wait_for_media():
    """Wait until media has arrived in every format of every channel; returns
    the channels that are still incomplete after a while.

    A media server gives up on a channel for good if any of its directories
    is missing on startup."""
    print('\n== waiting for media to arrive on puffer ==')
    dirs = expected_media_dirs()

    # start_receivers() removed the old ones; captions are optional
    wait_for(None, 'ls -d {}/*/ready/*/ 2>/dev/null | grep -vc captions || true'
             .format(MEDIA_DIR), lambda v: v >= len(dirs),
             '{} format directories'.format(len(dirs)), timeout=120,
             required=False)
    if DRY_RUN:
        return []

    missing = [d for d in dirs if not os.path.isdir(d)]
    for d in missing:
        print('  WARNING: missing ' + d)
    return sorted({d.split('/')[-3] for d in missing})


def enter_maintenance():
    """Viewers first, so that they see the message while the rest stops."""
    stop_media_servers()
    start_media_servers(maintenance=True)
    stop_media()


def relaunch():
    start_receivers()

    started = 0
    for group in GROUPS:
        started = start_group(group, started)
    verify_decoders()

    incomplete = wait_for_media()

    # only now, so that viewers go straight from the message to the video
    stop_media_servers()
    start_media_servers(maintenance=False)
    return incomplete


def main():
    global DRY_RUN

    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--maintenance', action='store_true',
                       help='stop everything and serve the maintenance message')
    group.add_argument('--relaunch', action='store_true',
                       help='restart everything and serve video')
    parser.add_argument('--dry-run', action='store_true',
                        help='print every command without running any')
    args = parser.parse_args()

    DRY_RUN = args.dry_run
    if DRY_RUN:
        print('DRY RUN: nothing below is executed')

    if args.relaunch:
        check_settings()  # before stopping anything

    enter_maintenance()
    incomplete = relaunch() if args.relaunch else []

    if DRY_RUN:
        print('\nDRY RUN complete.')
    elif args.maintenance:
        print('\nPuffer is in maintenance mode, and everything else is '
              'stopped.\nRun ./launch_puffer.py --relaunch when ready.')
    elif incomplete:
        sys.exit('\nPuffer is up, except for these channels: {}'
                 .format(' '.join(incomplete)))
    else:
        print('\nPuffer is up.')


if __name__ == '__main__':
    main()
