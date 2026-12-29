"""Fail closed if a generated experiment stops executing production lookup."""
import unittest
import production_shader as shader


class SourceBinding(unittest.TestCase):
    def test_actual_production_functions_are_present_verbatim(self):
        source = shader.SOURCE.read_text(encoding='utf-8')
        result = shader.lookup_source()
        for name in ('lookup_persistent_hierarchy_leaf', 'lookup_compact_display_leaf',
                     'quantize_persistent_hierarchy_barycentric',
                     'persistent_hierarchy_child_record'):
            self.assertIn(shader.function(source, name), result)

    def test_missing_function_is_rejected(self):
        with self.assertRaises(ValueError):
            shader.function('bool another() {return true;}', 'lookup_persistent_hierarchy_leaf')


if __name__ == '__main__':
    unittest.main()
