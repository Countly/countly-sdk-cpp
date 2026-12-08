#!/usr/bin/env python3
"""Writes the source of the launch app's screens, so that the app is the size of a real one."""
# Each screen is a translation unit of its own: a model with text, a list and named values, its encoding and decoding,
# and a screen class that renders it. Only the first screen is shown by the benchmark; the others are reachable from
# the catalog, as an app's later screens are, so the linker keeps their code. The count sets the app's size.
#
# usage: screens.py OUT_DIR COUNT

import os
import sys

SCREEN = """#include "screens.hpp"

#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace app {{
namespace {{
struct Model{index} {{
  std::string title = "Screen {index}";
  std::vector<std::string> items;
  std::map<std::string, double> values;
}};

std::string encode(const Model{index} &model) {{
  std::ostringstream out;
  out << model.title << '|';
  for (const std::string &item : model.items) {{
    out << item << ';';
  }}
  out << '|';
  for (const auto &value : model.values) {{
    out << value.first << '=' << value.second << ';';
  }}
  return out.str();
}}

Model{index} decode(const std::string &text) {{
  Model{index} model;
  std::istringstream in(text);
  std::getline(in, model.title, '|');
  std::string items;
  std::getline(in, items, '|');
  std::istringstream itemStream(items);
  std::string item;
  while (std::getline(itemStream, item, ';')) {{
    if (!item.empty()) {{
      model.items.push_back(item);
    }}
  }}
  std::string values;
  std::getline(in, values);
  std::istringstream valueStream(values);
  std::string pair;
  while (std::getline(valueStream, pair, ';')) {{
    const size_t equals = pair.find('=');
    if (equals != std::string::npos) {{
      model.values[pair.substr(0, equals)] = std::stod(pair.substr(equals + 1));
    }}
  }}
  return model;
}}

class Screen{index} : public Screen {{
public:
  std::string name() const override {{ return "screen_{index}"; }}

  std::string render() const override {{
    Model{index} model;
    for (int row = 0; row < {rows}; row++) {{
      model.items.push_back("row " + std::to_string(row) + " of {index}");
      model.values["value_" + std::to_string(row)] = row * {index}.5;
    }}
    const Model{index} copy = decode(encode(model));
    std::ostringstream out;
    out << copy.title << ": " << copy.items.size() << " rows, " << copy.values.size() << " values";
    return out.str();
  }}
}};
}} // namespace

Screen *screen{index}() {{
  static Screen{index} screen;
  return &screen;
}}
}} // namespace app
"""


def main():
    """Writes every screen, the catalog that lists them, and its header."""
    if len(sys.argv) != 3:
        sys.exit("usage: screens.py OUT_DIR COUNT")
    out, count = sys.argv[1], int(sys.argv[2])
    os.makedirs(out, exist_ok=True)
    for index in range(count):
        with open(os.path.join(out, f"screen_{index}.cpp"), "w", encoding="utf-8") as fh:
            fh.write(SCREEN.format(index=index, rows=10 + index % 7))
    with open(os.path.join(out, "screens.hpp"), "w", encoding="utf-8") as fh:
        fh.write("#ifndef APP_SCREENS_HPP_\n#define APP_SCREENS_HPP_\n\n#include <string>\n#include <vector>\n\n"
                 "namespace app {\n\n/**\n * One screen of the app.\n */\nclass Screen {\npublic:\n"
                 "  virtual ~Screen() = default;\n\n  /**\n   * The screen's name.\n   */\n"
                 "  virtual std::string name() const = 0;\n\n  /**\n   * Builds the screen's content as text.\n   */\n"
                 "  virtual std::string render() const = 0;\n};\n\n/**\n * Every screen of the app.\n */\n"
                 "std::vector<Screen *> catalog();\n\n} // namespace app\n\n#endif\n")
    with open(os.path.join(out, "catalog.cpp"), "w", encoding="utf-8") as fh:
        fh.write('#include "screens.hpp"\n\nnamespace app {\n')
        fh.writelines(f"Screen *screen{index}();\n" for index in range(count))
        fh.write("\nstd::vector<Screen *> catalog() {\n  return {\n")
        fh.writelines(f"      screen{index}(),\n" for index in range(count))
        fh.write("  };\n}\n} // namespace app\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
