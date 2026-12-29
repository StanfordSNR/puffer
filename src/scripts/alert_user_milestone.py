#!/usr/bin/env python3

"""Post to Zulip when the number of user accounts passes a milestone."""

import os
import sys
import json
import argparse

import yaml
import requests

from helpers import connect_to_postgres


FIRST_MILESTONE = 500000
STEP = 100000
DEFAULT_STATE = os.path.expanduser('~/.puffer_user_milestone')


def count_user_accounts(yaml_settings):
    conn = connect_to_postgres(yaml_settings)
    try:
        with conn.cursor() as cursor:
            cursor.execute('SELECT COUNT(*) FROM auth_user')
            return cursor.fetchone()[0]
    finally:
        conn.close()


def milestone_reached(count):
    """The highest milestone this count has reached, or None below the first."""
    if count < FIRST_MILESTONE:
        return None
    return FIRST_MILESTONE + (count - FIRST_MILESTONE) // STEP * STEP


def read_state(path):
    """(whether the state file existed, the last milestone announced)."""
    try:
        with open(path) as fh:
            return True, json.load(fh).get('last_milestone')
    except FileNotFoundError:
        return False, None


def write_state(path, milestone, count):
    # write and rename, so that a crash cannot leave a half-written state file
    tmp_path = path + '.tmp'
    with open(tmp_path, 'w') as fh:
        json.dump({'last_milestone': milestone, 'count': count}, fh)
    os.replace(tmp_path, path)


def post_to_zulip(stream, content):
    payload = [
        ('type', 'stream'),
        ('to', stream),
        ('subject', 'User accounts'),
        ('content', content),
    ]
    response = requests.post(
        os.environ['ZULIP_URL'], data=payload,
        auth=(os.environ['ZULIP_BOT_EMAIL'], os.environ['ZULIP_BOT_TOKEN']))
    if response.status_code != requests.codes.ok:
        sys.exit('Failed to post to Zulip: {} {}'
                 .format(response.status_code, response.text))
    print('Posted to Zulip')


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('yaml_settings')
    parser.add_argument('--stream', default='puffer-notification',
                        help='Zulip stream to post to (default: %(default)s)')
    parser.add_argument('--state', default=DEFAULT_STATE,
                        help='file recording the last milestone announced '
                             '(default: %(default)s)')
    parser.add_argument('--dry-run', action='store_true',
                        help='report what would happen; post nothing, '
                             'record nothing')
    args = parser.parse_args()

    with open(args.yaml_settings) as fh:
        yaml_settings = yaml.safe_load(fh)

    count = count_user_accounts(yaml_settings)
    reached = milestone_reached(count)
    existed, last_announced = read_state(args.state)

    print('{:,} user accounts; highest milestone reached {}, last announced {}'
          .format(count, reached, last_announced))

    if not existed:
        # do not announce a milestone that was passed before the first run
        if args.dry_run:
            print('Dry run: would record milestone {} without announcing it'
                  .format(reached))
        else:
            write_state(args.state, reached, count)
            print('First run: recorded milestone {} without announcing it'
                  .format(reached))
        return

    if reached is None:
        print('Below the first milestone of {:,}; nothing to do'
              .format(FIRST_MILESTONE))
        return

    if last_announced is not None and reached <= last_announced:
        print('Milestone {:,} already announced; nothing to do'
              .format(reached))
        return

    content = ('Puffer has {:,} user accounts, passing {:,}.'
               .format(count, reached))
    if last_announced is not None and reached > last_announced + STEP:
        content += (' The last milestone announced was {:,}.'
                    .format(last_announced))

    if args.dry_run:
        print('Dry run: would post to stream "{}":\n  {}'
              .format(args.stream, content))
        return

    post_to_zulip(args.stream, content)
    write_state(args.state, reached, count)


if __name__ == '__main__':
    main()
