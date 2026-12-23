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

// Shortens class, function and field names for display, and tells the app's own
// code from the platform's.

import {shortClassName} from '../dev.perfetto.Memscope/heap_dump_explorer/components';

const CLASS_OBJECT_RE = /^java\.lang\.Class<(.*)>$/;

// The class whose statics a java.lang.Class<X> object holds, if it is one.
export function staticsOf(className: string): string | undefined {
  return CLASS_OBJECT_RE.exec(className)?.[1];
}

// 'java.util.HashMap$Node' → 'HashMap$Node', and
// 'java.lang.Class<com.example.Foo>' → 'Foo (static)'.
export function classLabel(className: string): string {
  const statics = staticsOf(className);
  return statics === undefined
    ? shortClassName(className)
    : `${shortClassName(statics)} (static)`;
}

// 'com.example.Foo$Bar.baz' → 'Foo$Bar.baz',
// 'Java_com_example_Foo_baz' → 'Foo.baz', and
// 'void mandel::Tile<int>::render(int, int)' → 'Tile::render'.
export function functionLabel(name: string): string {
  if (!isCppFunction(name)) {
    return (jniMethod(name) ?? name).split('.').slice(-2).join('.');
  }
  // Operators have brackets and spaces in their names; leave them alone.
  if (name.includes('operator')) return name;
  return qualifiedName(name).split('::').slice(-2).join('::');
}

// The package of a Java function, or of the Java method that a JNI function
// implements. Undefined for other native functions.
export function packageOf(name: string): string | undefined {
  if (isCppFunction(name)) return undefined;
  return (
    (jniMethod(name) ?? name).split('.').slice(0, -2).join('.') || undefined
  );
}

// 'Java_com_example_Foo_bar' → 'com.example.Foo.bar'. Underscores that are part
// of a name are escaped as _1, and overloads have their signature after __.
function jniMethod(name: string): string | undefined {
  const mangled = /^Java_(.+?)(?:__.*)?$/.exec(name)?.[1];
  return mangled?.replace(/_(?![0-3])/g, '.').replace(/_1/g, '_');
}

function isCppFunction(name: string): boolean {
  return name.includes('::') || name.includes('(');
}

// 'void mandel::Tile<int>::render(int, int)' → 'mandel::Tile::render'.
function qualifiedName(cppFunction: string): string {
  const bare = stripBrackets(stripBrackets(cppFunction, '<', '>'), '(', ')')
    .replace(/ const\b.*$/, '')
    .trim();
  return bare.slice(bare.lastIndexOf(' ') + 1);
}

// Removes every balanced bracket pair and what is inside it.
function stripBrackets(s: string, open: string, close: string): string {
  let depth = 0;
  let out = '';
  for (const ch of s) {
    if (ch === open) depth++;
    if (depth === 0) out += ch;
    if (ch === close && depth > 0) depth--;
  }
  return out;
}

// Splits a heap graph field name, 'com.example.Foo.bar', into the class that
// declares it and the field itself. Array slots have no field name.
export function splitField(field: string): {
  readonly declaredBy?: string;
  readonly name: string;
} {
  const dot = field.lastIndexOf('.');
  return dot === -1
    ? {name: field}
    : {declaredBy: field.slice(0, dot), name: field.slice(dot + 1)};
}

const PRIMITIVES = new Set([
  'boolean',
  'byte',
  'char',
  'short',
  'int',
  'long',
  'float',
  'double',
  'void',
]);

const RUNTIME_RE =
  /^(?:java|javax|jdk|j\$|kotlin|kotlinx|dalvik|sun|libcore|android|androidx)\./;
const PLATFORM_RE = /^com\.(?:android|google\.android)\./;

/**
 * Makes a predicate for "is this one of the app's classes?", as opposed to the
 * runtime's or the platform's. Third-party libraries count as the app's: the
 * app chose to ship them. Platform packages count too when the process is the
 * one that owns them, e.g. com.android.systemui.* in System UI.
 */
export function makeIsAppClass(
  processName: string | undefined,
): (className: string) => boolean {
  const ownPackage = platformPackageOf(processName);
  return (className) => {
    const name = staticsOf(className) ?? className;
    // Arrays hold other things: what matters is who holds the array.
    if (name.endsWith('[]')) return false;
    if (PRIMITIVES.has(name) || RUNTIME_RE.test(name)) return false;
    if (!PLATFORM_RE.test(name)) return true;
    return ownPackage !== undefined && name.startsWith(`${ownPackage}.`);
  };
}

/**
 * The same for functions. The C++ standard library is compiled into the app's
 * libraries, but it is not the app's code either.
 */
export function makeIsAppFunction(
  processName: string | undefined,
): (name: string) => boolean {
  const isAppClass = makeIsAppClass(processName);
  return (name) =>
    isCppFunction(name)
      ? !qualifiedName(name).startsWith('std::')
      : isAppClass(name);
}

function platformPackageOf(processName?: string): string | undefined {
  const pkg = processName?.split(':')[0];
  if (pkg === undefined) return undefined;
  if (pkg === 'system_server') return 'com.android.server';
  if (!PLATFORM_RE.test(`${pkg}.`)) return undefined;
  const depth = pkg.startsWith('com.google.') ? 4 : 3;
  return pkg.split('.').slice(0, depth).join('.');
}
