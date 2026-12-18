def can_build(env, platform):
    env.module_add_dependencies("gdscript", ["jsonrpc", "websocket"], True)
    return True


def get_opts(platform):
    from SCons.Variables import BoolVariable

    # 2dog: opt-in experimental MIR JIT build option.
    return [
        BoolVariable(
            "gdscript_mir_jit",
            "Build experimental MIR-based GDScript runtime JIT (x86_64/arm64)",
            False,
        ),
    ]


def configure(env):
    pass


def get_doc_classes():
    return [
        "@GDScript",
        "GDScript",
        "GDScriptLanguageProtocol",
        "GDScriptSyntaxHighlighter",
        "GDScriptTextDocument",
        "GDScriptWorkspace",
    ]


def get_doc_path():
    return "doc_classes"
