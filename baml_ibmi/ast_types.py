"""AST and IBM i profile types for baml_ibmi."""

from __future__ import annotations
from dataclasses import dataclass, field
from typing import List, Optional


@dataclass
class TypeNode:
    """Represents a BAML type expression with optional IBM i lowering metadata."""
    kind: str  # "str", "int", "float", "decimal", "bool", "ref", "opt", "arr", "union"
    ref_name: Optional[str] = None
    inner: Optional["TypeNode"] = None
    union_arms: List["TypeNode"] = field(default_factory=list)
    # IBM i sizing / numeric profile
    varchar_len: int = 256
    explicit_varchar: bool = False
    int_digits: int = 10       # 3, 5, 10, or 20
    packed_prec: int = 15
    packed_scale: int = 2
    dim: int = 25


@dataclass
class EnumVariant:
    name: str
    aliases: List[str] = field(default_factory=list)
    description: Optional[str] = None


@dataclass
class EnumDef:
    name: str
    variants: List[EnumVariant] = field(default_factory=list)
    description: Optional[str] = None


@dataclass
class FieldConstraints:
    min_val: Optional[float] = None
    min_exclusive: bool = False
    max_val: Optional[float] = None
    max_exclusive: bool = False
    nonempty: bool = False


@dataclass
class FieldDef:
    name: str                  # Original .baml field name
    rpg_name: str              # RPG subfield name (preserved via dcl-subf)
    type_node: TypeNode
    aliases: List[str] = field(default_factory=list)
    description: Optional[str] = None
    constraints: FieldConstraints = field(default_factory=FieldConstraints)


@dataclass
class ClassDef:
    name: str
    fields: List[FieldDef] = field(default_factory=list)
    description: Optional[str] = None


@dataclass
class UnionArmDef:
    rpg_field: str
    tag_name: str
    type_node: TypeNode


@dataclass
class UnionDef:
    name: str
    disc_field: str = "kind"
    arms: List[UnionArmDef] = field(default_factory=list)


@dataclass
class ClientDef:
    name: str
    provider: str = "openai"   # canonical: "openai", "anthropic", "ollama", or raw unsupported string
    model: str = "gpt-4o-mini"
    base_url: str = ""
    max_tokens: int = 1024


@dataclass
class ParamDef:
    name: str
    rpg_name: str
    type_node: TypeNode


@dataclass
class FunctionDef:
    name: str
    params: List[ParamDef]
    return_type: TypeNode
    client_name: str
    prompt_template: str


@dataclass
class Diagnostic:
    level: str   # "ERROR" or "WARN"
    message: str
    context: str = ""


@dataclass
class BamlProgram:
    enums: List[EnumDef] = field(default_factory=list)
    classes: List[ClassDef] = field(default_factory=list)
    unions: List[UnionDef] = field(default_factory=list)
    clients: List[ClientDef] = field(default_factory=list)
    functions: List[FunctionDef] = field(default_factory=list)
    diagnostics: List[Diagnostic] = field(default_factory=list)
