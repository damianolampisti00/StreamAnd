# SPDX-License-Identifier: GPL-3.0-or-later
"""streamand <command>: the server's services and its management.

  streamand hub                 the entry point phones connect to (TLS 3970)
  streamand bridge              WebSocket front door for a tunnel (127.0.0.1:3971)
  streamand android [options]   the Android device service (--help for options)

  streamand pair [--profile <name>]...
                                a one-time code to pair a phone (10 minutes); the
                                phone may open every profile, or only those named
  streamand devices             paired phones and other keys
  streamand revoke <id>         remove a phone's key and end its connections
  streamand stop-all            end every session and connection now
  streamand remote <wss://...>  the tunnel address given to phones when pairing
                                ("none" to clear)
  streamand cert                the server certificate's fingerprint
  streamand apps                the Android device's apps (+ = a profile already)
  streamand apps add <package> [--title T] [--no-audio] [--no-notify] [--keep]
  streamand apps remove <profile>
                                (phones can do the same: swipe down, "Add an app")
  streamand keys add <id> [--profile <name>]... [--default]
                                a key made by hand (for clients without pairing)
  streamand fetch-deps          download scrcpy-server and sndcpy (checked by SHA-256)
  streamand doctor              check the installation and say what to fix
  streamand diag                a bundle of logs and settings (no secrets) for a bug report
  streamand paths               where configuration and data live
"""
import argparse
import os
import socket
import sys

from . import __version__, config, keys


def stop_all():
    """asks the Android service to end every session and connection"""
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    try:
        s.connect(config.ANDROID_SOCK)
        s.sendall(b'\x10stop')
        return True
    except OSError as e:
        print('The Android service is not reachable (%s): nothing to stop.' % e)
        return False
    finally:
        s.close()


def lan_addresses():
    """the server's own addresses, to tell the user what to type on the phone"""
    found = set()
    try:
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.connect(('192.0.2.1', 9))  # no packet is sent: only picks the route
            found.add(s.getsockname()[0])
    except OSError:
        pass
    return sorted(found) or ['<this computer\'s address>']


def cmd_pair(argv):
    from . import security
    ap = argparse.ArgumentParser(prog='streamand pair')
    ap.add_argument('--profile', action='append', default=[], help='a profile the phone may open (repeatable)')
    a = ap.parse_args(argv)
    scopes = ['route:android:' + p for p in a.profile] or ['route:android', 'route:android:*']
    scopes.append('route:notify')
    security.ensure_cert()
    code = security.new_pairing(scopes)
    print('Pairing open for %d minutes.' % security.PAIRING_MINUTES)
    print('On the phone, in StreamAnd:')
    # the phone assumes 3970 when no port is given
    port = '' if config.HUB_PORT == 3970 else ':%d' % config.HUB_PORT
    print('  server: %s' % ' or '.join(h + port for h in lan_addresses()))
    print('  code:   %s' % code)
    print('The phone shows this fingerprint after pairing: %s' % security.fingerprint())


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
        list_keys()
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


def cmd_apps(argv):
    from . import android, apps
    ap = argparse.ArgumentParser(prog='streamand apps')
    sub = ap.add_subparsers(dest='op')
    p = sub.add_parser('add')
    p.add_argument('package')
    p.add_argument('--title')
    p.add_argument('--no-audio', action='store_true')
    p.add_argument('--no-notify', action='store_true')
    p.add_argument('--close-after', action='store_true', help='close the app when its idle session ends')
    p.add_argument('--restart', action='store_true', help='force-stop the app when starting a new session')
    p.add_argument('--keep', action='store_true', help=argparse.SUPPRESS)  # old spelling; now the default
    p = sub.add_parser('remove')
    p.add_argument('profile')
    a = ap.parse_args(argv)
    if a.op == 'remove':
        if not apps.remove(a.profile):
            sys.exit('no profile "%s"' % a.profile)
        print('Profile "%s" removed.' % a.profile)
        return
    try:
        found = apps.installed(android.adb_any)
    except RuntimeError as e:
        sys.exit('cannot list the device\'s apps: %s' % e)
    if a.op == 'add':
        match = [x for x in found if x['package'] == a.package]
        if not match and not a.title:
            sys.exit('%s is not on the device' % a.package)
        name = apps.add(a.package, a.title or match[0]['title'], audio=not a.no_audio,
                        notify=not a.no_notify, keep_app=not a.close_after, restart=a.restart)
        print('Profile "%s" for %s.' % (name, a.package))
        return
    have = {p['app']: n for n, p in apps.load().items()}
    for x in found:
        print('%s %-32s %-40s %s' % ('+' if x['package'] in have else ' ', x['title'], x['package'],
                                     'system' if x['system'] else ''))


def list_keys():
    for kid, (_, scopes) in sorted(keys.load().items()):
        print('%-20s %s' % (kid, ', '.join(sorted(scopes))))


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
    elif cmd == 'pair':
        cmd_pair(rest)
    elif cmd == 'devices':
        list_keys()
    elif cmd == 'revoke':
        if len(rest) != 1:
            sys.exit('usage: streamand revoke <id>')
        if not keys.remove(rest[0]):
            sys.exit('no key "%s"' % rest[0])
        config.audit('revoked', rest[0])
        print('Key "%s" removed; ending open connections.' % rest[0])
        stop_all()
    elif cmd == 'stop-all':
        if stop_all():
            config.audit('stop-all')
            print('Every session and connection ended.')
    elif cmd == 'remote':
        if len(rest) != 1 or not (rest[0] == 'none' or rest[0].startswith('wss://')):
            sys.exit('usage: streamand remote wss://<host>/streamand | none')
        if rest[0] == 'none':
            if os.path.exists(config.REMOTE_URL):
                os.unlink(config.REMOTE_URL)
        else:
            config.private_file(config.REMOTE_URL, rest[0] + '\n')
        print('Phones paired from now on get: %s' % rest[0])
    elif cmd == 'cert':
        from . import security
        security.ensure_cert()
        print(security.fingerprint())
    elif cmd == 'keys':
        cmd_keys(rest)
    elif cmd == 'apps':
        cmd_apps(rest)
    elif cmd == 'fetch-deps':
        from . import deps
        try:
            print('\n'.join(deps.fetch()))
        except (OSError, RuntimeError) as e:
            sys.exit('download failed: %s' % e)
    elif cmd == 'doctor':
        from . import doctor
        sys.exit(doctor.doctor())
    elif cmd == 'diag':
        from . import doctor
        doctor.diag(rest[0] if rest else None)
    elif cmd == 'paths':
        for name in ('CONFIG', 'DATA', 'RUNTIME', 'PROFILES', 'KEYS_FILE', 'DEPS'):
            print('%-10s %s' % (name.lower(), getattr(config, name)))
    else:
        sys.exit('unknown command %r (streamand --help)' % cmd)


if __name__ == '__main__':
    main()
