"""Dependency-free validator for every keyword used in the supplied diagnostics schema.

This is deliberately not a general JSON Schema implementation. Unknown validation
keywords raise rather than silently skipping constraints.
"""
import re


def validate(instance, schema, root=None, path="$"):
    root = schema if root is None else root
    annotations = {"$schema", "$id", "title", "description", "$defs"}
    supported = {"$ref", "type", "const", "enum", "required", "properties",
                 "additionalProperties", "items", "minItems", "minimum", "minLength", "pattern"}
    assert not (schema.keys() - annotations - supported), "unknown schema constraint"
    if "$ref" in schema:
        ref = root
        assert schema["$ref"].startswith("#/")
        for part in schema["$ref"][2:].split("/"):
            ref = ref[part.replace("~1", "/").replace("~0", "~")]
        validate(instance, ref, root, path)
    if "const" in schema:
        assert instance == schema["const"], f"{path}: const"
    if "enum" in schema:
        assert instance in schema["enum"], f"{path}: enum"
    kinds = {"object": dict, "array": list, "string": str, "integer": int}
    if "type" in schema:
        assert type(instance) is kinds[schema["type"]], f"{path}: type"
    if isinstance(instance, dict):
        assert set(schema.get("required", [])) <= instance.keys(), f"{path}: required"
        properties = schema.get("properties", {})
        if schema.get("additionalProperties") is False:
            assert instance.keys() <= properties.keys(), f"{path}: additionalProperties"
        for key in instance.keys() & properties.keys():
            validate(instance[key], properties[key], root, path + "." + key)
    if isinstance(instance, list):
        assert len(instance) >= schema.get("minItems", 0), f"{path}: minItems"
        if "items" in schema:
            for i, item in enumerate(instance):
                validate(item, schema["items"], root, f"{path}[{i}]")
    if isinstance(instance, str):
        assert len(instance) >= schema.get("minLength", 0), f"{path}: minLength"
        if "pattern" in schema:
            assert re.search(schema["pattern"], instance), f"{path}: pattern"
    if "minimum" in schema:
        assert instance >= schema["minimum"], f"{path}: minimum"
