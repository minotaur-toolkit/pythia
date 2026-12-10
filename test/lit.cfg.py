import os
import sys
import lit.formats
from lit.llvm import llvm_config

config.name = "Pythia"
config.test_format = lit.formats.ShTest()
config.suffixes = [".mir", ".ll", ".test"]
config.test_source_root = os.path.dirname(__file__)
config.test_exec_root = os.path.join(config.pythia_obj_root, "test")

llvm_config.with_environment("PATH", config.pythia_tools_dir, append_path=True)
llvm_config.with_environment("PATH", config.llvm_tools_dir, append_path=True)
llvm_config.add_tool_substitutions(
    ["pythia", "llc", "FileCheck", "not"],
    [config.pythia_tools_dir, config.llvm_tools_dir],
)

config.substitutions.append(("%python", sys.executable))
config.substitutions.append(("%pythia_src", config.pythia_src_root))
config.substitutions.append(("%pythia_bin", config.pythia_tools_dir))
config.substitutions.append(("%llvm_bin", config.llvm_tools_dir))
