#pragma once

namespace neurus::script
{

// Executed into private interpreter-local namespaces in both the embedded host
// and the isolated unit-test child. Plugin paths never enter sys.path.
inline constexpr const char* kPluginImportSource = R"PY(
import builtins
import importlib
import importlib.util
import pathlib
import sys
import types

_plugin_dependencies = None
_plugin_test_owner = None
_plugin_test_root = None
_original_import = builtins.__import__
_original_import_module = importlib.import_module
_provider_violation = ImportError

def _declared_owner(namespace, filename):
    if _plugin_test_owner is not None and filename:
        try:
            if pathlib.Path(filename).resolve().is_relative_to(_plugin_test_root):
                return _plugin_test_owner
        except (OSError, ValueError, TypeError):
            pass
    parts = namespace.split('.')
    if len(parts) > 1 and parts[0] == 'neurus_plugins':
        return parts[1]
    return None

def set_plugin_dependencies(edges, test_owner=None, test_root=None):
    global _plugin_dependencies, _plugin_test_owner, _plugin_test_root
    _plugin_dependencies = {name: frozenset(deps) for name, deps in edges}
    _plugin_test_owner = test_owner
    _plugin_test_root = pathlib.Path(test_root).resolve() if test_root else None

def clear_plugin_dependencies():
    global _plugin_dependencies, _plugin_test_owner, _plugin_test_root
    _plugin_dependencies = None
    _plugin_test_owner = None
    _plugin_test_root = None

def _import_origin(frame):
    while frame is not None:
        owner = _declared_owner(frame.f_globals.get('__name__', ''),
                                frame.f_globals.get('__file__'))
        if owner is not None:
            return owner
        frame = frame.f_back
    return None

def check_provider_edge(origin, target):
    if _plugin_dependencies is None or origin is None:
        return
    if target.startswith('neurus_plugins.'):
        destination = target.split('.')[1]
        if destination != origin and destination not in _plugin_dependencies.get(origin, ()):
            raise _provider_violation("plugin '%s' has not declared provider '%s'" % (origin, destination))

def _guarded_import_module(name, package=None):
    if _plugin_dependencies is not None:
        origin = _import_origin(sys._getframe(1))
        target = importlib.util.resolve_name(name, package) if name.startswith('.') else name
        check_provider_edge(origin, target)
    return _original_import_module(name, package)

def check_plugin_imports(name, globals=None, fromlist=(), level=0):
    if _plugin_dependencies is None or globals is None:
        return
    caller = globals.get('__package__') or globals.get('__name__', '')
    origin = _declared_owner(globals.get('__name__', ''), globals.get('__file__'))
    if origin is None:
        return
    package = globals.get('__package__') or caller.rpartition('.')[0]
    target = importlib.util.resolve_name('.' * level + name, package) if level else name
    targets = [target]
    if target == 'neurus_plugins':
        targets.extend(target + '.' + child for child in fromlist or () if isinstance(child, str))
    for target in targets:
        check_provider_edge(origin, target)

def mount_plugin_package(name, root, on_mount=None):
    parent = sys.modules.get('neurus_plugins')
    if parent is None:
        parent = types.ModuleType('neurus_plugins')
        parent.__path__ = []
        sys.modules['neurus_plugins'] = parent
    key = 'neurus_plugins.' + name
    if key in sys.modules:
        return key
    initializer = pathlib.Path(root) / '__init__.py'
    if initializer.is_file():
        spec = importlib.util.spec_from_file_location(
            key, initializer, submodule_search_locations=[root])
        module = importlib.util.module_from_spec(spec)
        sys.modules[key] = module
        try:
            if on_mount is not None:
                on_mount(name, root)
            spec.loader.exec_module(module)
        except BaseException:
            sys.modules.pop(key, None)
            raise
    else:
        module = types.ModuleType(key)
        module.__package__ = key
        module.__path__ = [root]
        sys.modules[key] = module
        if on_mount is not None:
            on_mount(name, root)
    setattr(parent, name, module)
    return key
)PY";

} // namespace neurus::script
