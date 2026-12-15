// Copyright (C) 2026 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// Entry point of the component test harness (component_harness.html). Mounts
// a single fixture, selected via #fixture=<name>, in isolation.

// Keep this import first.
import '../base/static_initializers';
import '../assets/typefaces.scss';
import '../assets/common.scss';
import './harness.scss';
import m from 'mithril';
import {ThemeProvider} from '../frontend/theme_provider';
import {Anchor} from '../widgets/anchor';
import {OverlayContainer} from '../widgets/overlay_container';
import {Switch} from '../widgets/switch';
import {
  type FixtureArgs,
  type HarnessWindow,
  collectFixtures,
} from './registry';

// Every *.fixture.ts under ui/src, discovered at build time. The literal
// pattern and options are required by Vite's static analysis. Only this
// bundle (built with --enable-component-harness) contains this glob, so
// fixtures never end up in the shipped UI.
const fixtures = collectFixtures(
  import.meta.glob('../**/*.fixture.ts', {eager: true, import: 'default'}),
);

const NAV_SCROLL_KEY = 'pf-harness-nav-scroll';

function loadNavScroll(): number | undefined {
  try {
    const raw = sessionStorage.getItem(NAV_SCROLL_KEY);
    if (raw === null) return undefined;
    const value = Number(raw);
    return Number.isFinite(value) ? value : undefined;
  } catch {
    return undefined;
  }
}

function saveNavScroll(scrollTop: number): void {
  try {
    sessionStorage.setItem(NAV_SCROLL_KEY, String(scrollTop));
  } catch {
    // Ignore storage errors in restricted contexts.
  }
}

interface HarnessState {
  readonly hash: string;
  fixtureName: string | undefined;
  theme: 'light' | 'dark';
  chromeless: boolean;
  showGuides: boolean;
  component: m.Component | undefined;
  mountKey: number;
}

function parseHash(mountKey: number): HarnessState {
  const hash = location.hash;
  const params = new URLSearchParams(hash.slice(1));
  const fixtureName = params.get('fixture') ?? undefined;
  const theme: 'light' | 'dark' =
    params.get('theme') === 'dark' ? 'dark' : 'light';
  const chromeless = params.get('chromeless') === '1';
  const showGuides = !chromeless && params.get('guides') !== '0';
  const args: Record<string, string> = {};
  for (const [key, value] of params) {
    if (
      key === 'fixture' ||
      key === 'theme' ||
      key === 'guides' ||
      key === 'chromeless'
    ) {
      continue;
    }
    args[key] = value;
  }

  const fixture =
    fixtureName === undefined ? undefined : fixtures.get(fixtureName);
  const harnessWindow = window as unknown as HarnessWindow;
  harnessWindow.__events = [];
  harnessWindow.__harnessReady = false;
  harnessWindow.__harnessHash = undefined;
  harnessWindow.__harnessError =
    fixtureName !== undefined && fixture === undefined
      ? `Unknown fixture: '${fixtureName}'`
      : undefined;

  const component =
    typeof fixture === 'function' ? fixture(args as FixtureArgs) : undefined;
  return {
    hash,
    fixtureName,
    theme,
    chromeless,
    showGuides,
    component,
    mountKey,
  };
}

function main() {
  const harnessWindow = window as unknown as HarnessWindow;
  let state = parseHash(0);
  const tree = buildTree(Array.from(fixtures.keys()));

  window.addEventListener('hashchange', () => {
    state = parseHash(state.mountKey + 1);
    m.redraw();
  });

  // Links keep the current theme and guides toggle.
  const hrefFor = (name: string) => {
    const next = new URLSearchParams({fixture: name});
    if (state.theme === 'dark') next.set('theme', 'dark');
    if (!state.showGuides) next.set('guides', '0');
    return `#${next}`;
  };
  const updateHashParam = (key: string, value: string | undefined) => {
    const next = new URLSearchParams(location.hash.slice(1));
    if (value !== undefined) {
      next.set(key, value);
    } else {
      next.delete(key);
    }
    const hash = next.toString();
    const nextHash = hash === '' ? '' : `#${hash}`;
    const base = `${location.pathname}${location.search}`;
    history.replaceState(null, '', `${base}${nextHash}`);
    harnessWindow.__harnessHash = nextHash;
  };
  const chromelessHref = () => {
    const next = new URLSearchParams(location.hash.slice(1));
    next.set('chromeless', '1');
    return `#${next}`;
  };
  const setTheme = (nextTheme: 'light' | 'dark') => {
    state.theme = nextTheme;
    updateHashParam('theme', nextTheme === 'dark' ? 'dark' : undefined);
  };
  const setShowGuides = (enabled: boolean) => {
    state.showGuides = enabled;
    updateHashParam('guides', enabled ? undefined : '0');
  };

  const markReady = () => {
    harnessWindow.__harnessReady = true;
    harnessWindow.__harnessHash = state.hash;
  };

  // Called on every redraw: mithril vnodes must not be reused across renders.
  const content = (): m.Children =>
    state.component
      ? // harness.scss draws crop marks around the fixture's root element so
        // it's obvious where the component's edges are, without changing its
        // layout. The fixture must come first: the marks anchor to it.
        m(
          '.harness-frame',
          {
            key: state.mountKey,
            oncreate: markReady,
          },
          [
            m(state.component),
            state.showGuides && [
              m('.harness-corner.harness-corner--tl'),
              m('.harness-corner.harness-corner--tr'),
              m('.harness-corner.harness-corner--bl'),
              m('.harness-corner.harness-corner--br'),
            ],
          ],
        )
      : m(
          'p.harness-placeholder',
          {
            key: state.mountKey,
            oncreate: markReady,
          },
          state.fixtureName === undefined
            ? 'Pick a fixture on the left.'
            : `Unknown fixture: '${state.fixtureName}'. Pick one on the left.`,
        );

  m.mount(document.body, {
    view: () =>
      m(
        ThemeProvider,
        {theme: state.theme},
        m(
          OverlayContainer,
          {fillHeight: true},
          m('.harness-layout', [
            // Tree of all fixtures, grouped by path, to help humans navigate.
            !state.chromeless &&
              m('nav.harness-nav', [
                m(
                  '.harness-nav__tree',
                  {
                    oncreate: ({dom}: m.VnodeDOM) => {
                      const saved = loadNavScroll();
                      if (saved !== undefined) {
                        dom.scrollTop = saved;
                      }
                      dom.addEventListener(
                        'scroll',
                        () => saveNavScroll(dom.scrollTop),
                        {passive: true},
                      );
                    },
                  },
                  renderTree(tree, (name) => ({
                    href: hrefFor(name),
                    active: name === state.fixtureName,
                  })),
                ),
                m('.harness-nav__controls', [
                  m(Switch, {
                    label: 'Dark mode',
                    checked: state.theme === 'dark',
                    onchange: (e: Event) =>
                      setTheme(
                        (e.target as HTMLInputElement).checked
                          ? 'dark'
                          : 'light',
                      ),
                  }),
                  m(Switch, {
                    label: 'Show guides',
                    checked: state.showGuides,
                    onchange: (e: Event) =>
                      setShowGuides((e.target as HTMLInputElement).checked),
                  }),
                  state.component !== undefined &&
                    m(
                      Anchor,
                      {
                        href: chromelessHref(),
                        startIcon: 'open_in_full',
                      },
                      'Open chromeless',
                    ),
                ]),
              ]),
            m(
              state.chromeless
                ? 'main#harness-root.harness-root--chromeless'
                : 'main#harness-root',
              content(),
            ),
          ]),
        ),
      ),
  });
}

// A node in the fixture tree: either a group (a path segment) or a fixture.
interface TreeNode {
  readonly label: string;
  // The full fixture name, for leaves.
  readonly fixture?: string;
  readonly children: TreeNode[];
}

// Builds a tree from fixture names, splitting them on '/'. Insertion order is
// kept, so siblings appear in the order the fixtures were collected.
function buildTree(names: string[]): TreeNode[] {
  const root: TreeNode = {label: '', children: []};
  for (const name of names) {
    let node = root;
    const parts = name.split('/');
    parts.forEach((part, i) => {
      const isLeaf = i === parts.length - 1;
      let child = node.children.find(
        (c) => c.label === part && (c.fixture !== undefined) === isLeaf,
      );
      if (child === undefined) {
        child = {label: part, fixture: isLeaf ? name : undefined, children: []};
        node.children.push(child);
      }
      node = child;
    });
  }
  return root.children;
}

function renderTree(
  nodes: TreeNode[],
  link: (name: string) => {href: string; active: boolean},
): m.Children {
  return m(
    'ul.harness-tree',
    nodes.map((node) => {
      if (node.fixture !== undefined) {
        const {href, active} = link(node.fixture);
        return m(
          'li',
          m(
            'a.harness-tree__leaf',
            {href, className: active ? 'harness-tree__leaf--active' : ''},
            node.label,
          ),
        );
      }
      return m('li', [
        m('.harness-tree__group', node.label),
        renderTree(node.children, link),
      ]);
    }),
  );
}

main();
