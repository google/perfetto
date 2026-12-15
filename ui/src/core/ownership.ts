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

// Records who owns an object, such as a tab, a sidebar item or a command, and
// finds who owns a point on the screen.
//
// The owner is stored on the object itself under a private Symbol key, so the
// object is passed on unchanged and class instances keep their methods. The
// key is set with a plain assignment, which makes it an own enumerable
// property: object spread ({...obj}) copies it, so the owner survives copies
// of the object.

import {FEATURE_ATTRIBUTE, type FeatureName} from '../base/feature_name';
import {OWNER_ATTRIBUTE} from '../base/owner_attribute';
import {getPortalOrigin} from '../widgets/portal';

const OWNER = Symbol('perfetto.owner');

// Separator used when encoding `{owner, feature}` into a single string key.
// NUL cannot appear in plugin IDs or FeatureName values, avoiding collisions
// with '/' in feature paths.
const ATTRIBUTION_KEY_SEP = '\0';

/** The owner of UI that core adds itself, rather than through a plugin. */
export const CORE_OWNER = 'core';

/** The owner of a point on the screen that has no owner label. */
export const UNATTRIBUTED = 'unattributed';

/** Who a point on the screen is credited to. */
export interface Attribution {
  readonly owner: string;
  readonly feature?: FeatureName;
}

/** Encodes an `Attribution` into a unique map/label key. */
export function attributionKey(attr: Attribution): string {
  return attr.feature
    ? `${attr.owner}${ATTRIBUTION_KEY_SEP}${attr.feature}`
    : attr.owner;
}

/** Decodes a key produced by `attributionKey()` back into an `Attribution`. */
export function parseAttributionKey(key: string): Attribution {
  const sep = key.indexOf(ATTRIBUTION_KEY_SEP);
  if (sep === -1) return {owner: key};
  return {
    owner: key.slice(0, sep),
    feature: key.slice(sep + 1) as FeatureName,
  };
}

/** Formats an `Attribution` for display (`owner/feature` or `owner`). */
export function formatAttribution(attr: Attribution): string {
  return attr.feature ? `${attr.owner}/${attr.feature}` : attr.owner;
}

interface Owned {
  [OWNER]?: string;
}

/**
 * Marks `obj` as owned by `owner`.
 *
 * The first owner wins: an object that already has an owner is left alone.
 * Objects that can't be extended (frozen, sealed or non-extensible) are
 * skipped, so callers never throw because of this.
 */
export function setOwner(obj: object, owner: string): void {
  if (!Object.isExtensible(obj)) return;
  const owned = obj as Owned;
  if (owned[OWNER] !== undefined) return;
  owned[OWNER] = owner;
}

/** Returns the owner of `obj`, or undefined if it was never marked. */
export function getOwner(obj: object): string | undefined {
  return (obj as Owned)[OWNER];
}

/**
 * Copies the owner of `from` onto `to`, for places where an object is rebuilt
 * into a new one. Returns `to`.
 */
export function carryOwner<T extends object>(from: object, to: T): T {
  const owner = getOwner(from);
  if (owner !== undefined) setOwner(to, owner);
  return to;
}

/**
 * Returns who owns `el` (and optional sub-feature within that owner), from the
 * nearest owner and feature labels on it or above it, following portal origins
 * back to the tree where each portal was rendered. A feature label only applies
 * within the owner that contains it and never crosses an outer owner boundary.
 * Use this if you have the element.
 */
export function findAttributionForElement(el: Element | null): Attribution {
  let feature: FeatureName | undefined;
  let cur: Element | null = el;
  while (cur !== null) {
    if (feature === undefined) {
      const f = cur.getAttribute(FEATURE_ATTRIBUTE);
      if (f) feature = f as FeatureName;
    }
    const owner = cur.getAttribute(OWNER_ATTRIBUTE);
    if (owner) {
      return feature ? {owner, feature} : {owner};
    }
    cur = getPortalOrigin(cur) ?? cur.parentElement;
  }
  return {owner: UNATTRIBUTED};
}

/**
 * Returns who owns an event's target (e.g. `e.target`). For non-Element nodes
 * such as text nodes, walks up to the parent element.
 */
export function findAttributionForEventTarget(
  target: EventTarget | null,
): Attribution {
  if (target instanceof Element) return findAttributionForElement(target);
  if (target instanceof Node) {
    return findAttributionForElement(target.parentElement);
  }
  return {owner: UNATTRIBUTED};
}

/**
 * Returns who owns what's drawn at (x, y) on the screen. Use this if you don't
 * have the element and only have a coordinate.
 */
export function findAttributionAt(x: number, y: number): Attribution {
  return findAttributionForElement(document.elementFromPoint(x, y));
}
