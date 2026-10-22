# SPDX-License-Identifier: GPL-3.0-or-later
"""streamand <command>: the server's services and its key management.

  streamand hub                 the entry point phones connect to (TCP 3970)
  streamand bridge              WebSocket front door for a tunnel (127.0.0.1:3971)
  streamand android [options]   the Android device service (--help for options)
  streamand keys list           key ids and what they may open
  streamand keys add <id> [--profile <name>]... [--default]
                                a new key (prints its secret once): it opens the
                                default profile, or only the profiles named
                                (--default adds the default profile back)
  streamand keys remove <id>
  streamand paths               where configuration and data live
"""
import argparse
import sys

from . import __version__, config, keys


def cmd_keys(argv):
    ap = argparse.ArgumentParser(prog='streamand keys')
    sub = ap.add_subparsers(dest='op', required=True)
    sub.add_parser('list')
    p = sub.add_parser('add')
    p.add_argument('id')
    p.add_argument('--profile', action='append', default=[], help='an app profile this key opens (repeatable)')
    p.add_argument('--default', action='store_true', help='also the default profile (when --profile is given)')
    p = sub.add_parser('remove')
    p.add_argument('id')
    a = ap.parse_args(argv)
    if a.op == 'list':
        for kid, (_, scopes) in sorted(keys.load().items()):
            print('%-20s %s' % (kid, ', '.join(sorted(scopes))))
    elif a.op == 'add':
        scopes = ['route:android:' + p for p in a.profile]
        if a.default or not a.profile:
            scopes.insert(0, 'route:android')
        try:
            secret = keys.add(a.id, scopes)
        except ValueError as e:
            sys.exit(str(e))
        print('Key "%s" (%s) saved in %s.' % (a.id, ', '.join(scopes), config.KEYS_FILE))
        print('On the phone, in data/streamand.conf of the StreamAnd app:')
        print('  keyid=%s' % a.id)
        if a.profile and not a.default:
            print('  profile=%s' % a.profile[0])
        print('  hubkey=%s' % secret)
    elif a.op == 'remove':
        if not keys.remove(a.id):
            sys.exit('no key "%s"' % a.id)
        print('Key "%s" removed.' % a.id)


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if not argv or argv[0] in ('-h', '--help', 'help'):
        print(__doc__.strip())
        return
    cmd, rest = argv[0], argv[1:]
    if cmd == '--version':
        print('streamand', __version__)
    elif cmd == 'hub':
        from . import hub
        hub.main()
    elif cmd == 'bridge':
        from . import bridge
        bridge.main()
    elif cmd == 'android':
        from . import android
        android.main(rest)
    elif cmd == 'keys':
        cmd_keys(rest)
    elif cmd == 'paths':
        for name in ('CONFIG', 'DATA', 'RUNTIME', 'PROFILES', 'KEYS_FILE', 'DEPS'):
            print('%-10s %s' % (name.lower(), getattr(config, name)))
    else:
        sys.exit('unknown command %r (streamand --help)' % cmd)


if __name__ == '__main__':
    main()
