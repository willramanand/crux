"""LC2. Check sealed declarations and prevent new name-based dispatch."""
from collections import Counter
from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
SOURCE = ROOT / 'src'
REGISTRY = SOURCE / 'lang_items.hpp'


def registry():
    return re.findall(r'\{LangItem::(\w+),\s*"(std\.[\w.]+)",\s*LangItemKind::(\w+)',
                      REGISTRY.read_text(encoding='utf-8'))


def sources():
    for path in sorted(SOURCE.rglob('*')):
        if path.suffix in {'.cpp', '.hpp', '.inc'} and path != REGISTRY:
            text = path.read_text(encoding='utf-8')
            yield path.relative_to(SOURCE).as_posix(), re.sub(r'//[^\n]*|/\*.*?\*/', '', text, flags=re.S)


class LangItemInventory(unittest.TestCase):
    def test_formatter_choices_match_registry(self):
        layout = (ROOT / 'tools' / 'fmt-cx' / 'layout.cx').read_text(encoding='utf-8')
        choices = re.search(r'fn lang_item\([^{]*\{\s*let names = "([^"]+)"\.bytes\(\)', layout)
        self.assertIsNotNone(choices)
        self.assertEqual(choices[1].split(), [name for name, _, _ in registry()])

    def test_registry_matches_shipped_sources(self):
        expected = registry()
        self.assertTrue(expected)
        self.assertEqual(len({name for name, _, _ in expected}), len(expected))
        found = []
        for path in (ROOT / 'stdlib' / 'std').rglob('*.cx'):
            text = path.read_text(encoding='utf-8')
            for match in re.finditer(r'^\s*@runtime::lang_item\("(\w+)"\)', text, re.M):
                module = re.search(r'^module ([\w:]+);', text, re.M)
                declaration = re.match(r'\s*pub (ref struct|struct|enum|interface) (\w+)', text[match.end():])
                self.assertIsNotNone(module, path)
                self.assertIsNotNone(declaration, path)
                kind = declaration[1].title().replace(' ', '')
                found.append((match[1], module[1].replace('::', '.') + '.' + declaration[2], kind))
        self.assertCountEqual(found, expected)

    def test_no_role_by_spelling(self):
        roles, paths, _ = zip(*registry())
        role = r'"(?:' + '|'.join(map(re.escape, roles)) + r')"'
        path = r'"(?:' + '|'.join(map(re.escape, paths)) + r')"'
        name = r'\bname(?:\.str\(\))?'
        compare = r'\s*(?:==|!=)\s*'
        owner = r'(?:\w+(?:\.|->))*'
        bare_alias = r'\b(?:string_view|cstr|wstr)_name\b'
        pattern = re.compile('|'.join([name + compare + role, role + compare + owner + name,
                                       path, bare_alias]))
        for source, text in sources():
            for match in pattern.finditer(text):
                self.fail(f'{source} uses a sealed role by spelling: {match[0]}')

    def test_literal_predicates_require_traits(self):
        header = (SOURCE / 'crux.hpp').read_text(encoding='utf-8')
        for predicate in ('string_view', 'c_string'):
            body = re.search(r'bool ' + predicate + r'\(\) const \{([^{}]*)\}', header)
            self.assertIsNotNone(body)
            self.assertNotRegex(body[1], r'\bname\b|_path\b')
        checker = (SOURCE / 'checker.cpp').read_text(encoding='utf-8')
        resolver = re.search(r'static const Structure\* require_lang_struct\(.*?\n\}'
                             r'\s*static Type lang_item_type\(.*?\n\}', checker, re.S)
        self.assertIsNotNone(resolver)
        self.assertIn('program.lang_struct(id)', resolver[0])
        self.assertNotRegex(resolver[0], r'\bcanonical_type\(|\bType\s*\{')

    def test_no_interface_lookup_by_module(self):
        # Only Range still uses the ops module spelling. An interface query must
        # start from the bound role, including in code generation.
        module = re.compile(r'"(std\.(?:iter|task|ops|hash|meta))"')
        found = [(source, name) for source, text in sources() for name in module.findall(text)]
        self.assertCountEqual(found, [('builtin_roles.hpp', 'std.meta'), ('checker.cpp', 'std.ops')])

    def test_builtin_registry_matches_shipped_sources(self):
        text = (SOURCE / 'builtin_roles.hpp').read_text(encoding='utf-8')
        modules = dict(re.findall(r'case BuiltinFamily::(\w+):\s*return "(std\.[\w.]+)";', text))
        rows = re.findall(r'\{BuiltinFamily::(\w+),\s*"([\w.]+)"\}', text)
        expected = [(modules[family], name) for family, name in rows]
        self.assertTrue(expected)
        self.assertEqual(len(set(expected)), len(expected))
        found = []
        for path in (ROOT / 'stdlib' / 'std').rglob('*.cx'):
            text = path.read_text(encoding='utf-8')
            for marker in re.finditer(r'^\s*@runtime::builtin\b', text, re.M):
                module = re.search(r'^module ([\w:]+);', text, re.M)
                declaration = re.match(r'\s*(?:pub(?:\(std\))?\s+)?(?:unsafe\s+)?fn\s+([\w.]+)',
                                       text[marker.end():])
                self.assertIsNotNone(module, path)
                self.assertIsNotNone(declaration, path)
                found.append((module[1].replace('::', '.'), declaration[1]))
        self.assertCountEqual(found, expected)

    def test_no_builtin_dispatch_by_link_name_or_module(self):
        shortcut = re.compile(r'crux_fn_std\.meta\$|(?:==|!=)\s*"std\.(?:atomic|memory(?:\.core)?)"'
                              r'|"std\.(?:atomic|memory(?:\.core)?)"\s*(?:==|!=)')
        for source, text in sources():
            for match in shortcut.finditer(text):
                self.fail(f'{source} dispatches by builtin spelling: {match[0]}')

    def test_remaining_module_dispatch(self):
        # These uses still serve other roles. Remove each entry with its caller
        # when migrating that family. A new use in any file fails the inventory.
        expected = {
            'checker.cpp': {
                'std.ops': 1, 'std.flags': 1, 'std.test': 2,
                'std.arch.x86_64': 1, 'std.arch.aarch64': 1,
            },
            'layout.cpp': {'std.math.linalg': 1},
        }
        pattern = re.compile(r'\bmodule_name\s*(?:==|!=)\s*"(std\.[\w.]+)"|'
                             r'"(std\.[\w.]+)"\s*(?:==|!=)\s*(?:\w+(?:\.|->))*module_name\b|'
                             r'\b(is_(?:memory|atomic)_module)\s*\(')
        actual = {}
        for source, text in sources():
            matches = Counter(a or b or c for a, b, c in pattern.findall(text))
            if matches:
                actual[source] = dict(matches)
        self.assertEqual(actual, expected)


if __name__ == '__main__':
    unittest.main()
