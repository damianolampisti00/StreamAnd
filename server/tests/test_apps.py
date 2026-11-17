# SPDX-License-Identifier: GPL-3.0-or-later
"""The device's app list and the profiles made from it."""
import argparse
import os

from streamand import apps, config
from streamand.android import load_profiles

LIST = """[server] INFO: List of apps:
 * Impostazioni                   com.android.settings
 - Revolut                        com.revolut.revolut
 - My OldBoy!                     com.fastemulator.gbc
 * Assistant\u00b7TODAY                com.huawei.intelligent
"""


def test_parse_user_apps_first():
    got = apps.parse(LIST)
    assert [x['package'] for x in got[:2]] == ['com.fastemulator.gbc', 'com.revolut.revolut']
    assert got[0] == {'package': 'com.fastemulator.gbc', 'title': 'My OldBoy!', 'system': False}
    assert all(x['system'] for x in got[2:])


def args():
    return argparse.Namespace(app=None, title='Android', dpi=200, font_scale=1.3, no_restart=False,
                              keep_app=False, apps=config.PROFILES, default=None)


def test_no_profiles_yet():
    if os.path.exists(config.PROFILES):
        os.unlink(config.PROFILES)
    assert load_profiles(args()) == ({}, None)


def test_add_remove():
    if os.path.exists(config.PROFILES):
        os.unlink(config.PROFILES)
    name = apps.add('com.revolut.revolut', 'Revolut')
    assert name == 'revolut'
    assert apps.add('com.revolut.revolut', 'Revolut') == 'revolut'  # once per package
    assert apps.add('org.other', 'Revolut') == 'revolut-2'
    profiles, default = load_profiles(args())
    assert default == 'revolut' and profiles['revolut']['notify'] and profiles['revolut']['keep_app']
    assert not profiles['revolut']['restart']
    assert apps.remove('revolut') and not apps.remove('revolut')
    assert list(apps.load()) == ['revolut-2']
