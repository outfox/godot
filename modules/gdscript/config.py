def can_build(env, platform):
    env.module_add_dependencies("gdscript", ["jsonrpc", "websocket"], True)
    return True


def get_opts(platform):
    from SCons.Variables import EnumVariable

    # 2dog: "auto" builds the MIR JIT into editor builds only (executable and libgodot).
    # Runtime libgodot has build-time IL compilation instead.
    return [
        EnumVariable(
            "gdscript_mir_jit",
            "Build experimental MIR-based GDScript runtime JIT (desktop x86_64/arm64); auto: editor builds only",
            "auto",
            ("auto", "yes", "no"),
        ),
    ]


def configure(env):
    # 2dog: the macro changes the GDScriptFunction and Object declarations, so every
    # translation unit must see it. Never define it on a module or test env clone.
    requested = env["gdscript_mir_jit"]
    if requested == "auto":
        requested = "yes" if env.editor_build else "no"
    env["gdscript_mir_jit_enabled"] = (
        requested == "yes"
        and env["platform"] in ["windows", "linuxbsd", "macos"]
        and env["arch"] in ["x86_64", "arm64"]
    )
    if env["gdscript_mir_jit_enabled"]:
        env.Append(CPPDEFINES=["GDSCRIPT_MIR_JIT_ENABLED"])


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
