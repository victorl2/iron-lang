"""Programs that read comments cannot require identical output after mutation."""
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

import comment_fuzz


# Seed 1 adds documentation above Plain and changes "none" to "has doc".
# Unlike reflection_metadata.iron this reads no tags and calls no docs() method.
PLAIN = """interface Describe {
    readonly func describe() -> String {
        comptime if typeinfo(Self).doc != null {
            return "has doc"
        }
        return "none"
    }
}

object Plain impl Describe {
    val a: Int
}
func main() {
    println(Plain(3).describe())
}
"""


class CommentFixtures(unittest.TestCase):
    def test_reflected_comments(self):
        field = PLAIN.replace('comptime if typeinfo(Self).doc != null {', 'comptime for f in fields(Self) {')
        field = field.replace('return "has doc"', 'comptime if f.doc != null { return "found" }')
        cases = {
            "plain": PLAIN,
            "object_tag": PLAIN.replace('typeinfo(Self).doc', 'typeinfo (Self).tag ("db")'),
            "split_doc": PLAIN.replace('typeinfo(Self).doc', 'typeinfo // type\n(Self). -- property\n doc'),
            "field_doc": field,
            "field_tag": field.replace('fields(Self)', 'fields (Self)').replace('f.doc', 'f.tag // key\n("db")'),
            "field_name": field.replace('f.doc != null', 'f.name == "a"'),
            "ordinary_doc": 'object Book { val doc: String }\nfunc main() { println(Book("a").doc) }',
        }
        with tempfile.TemporaryDirectory() as tmp, patch.object(comment_fuzz, 'CORPUS', tmp):
            for name, src in cases.items():
                Path(tmp, name + '.iron').write_text(src, encoding='utf-8')
                Path(tmp, name + '.expected').touch()
            selected = [Path(path).stem for path, _ in comment_fuzz.fixtures()]
            self.assertEqual(selected, ['field_name', 'ordinary_doc'])


if __name__ == '__main__':
    unittest.main()
