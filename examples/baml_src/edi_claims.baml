client<llm> ClaudeSonnet {
  provider anthropic
  options {
    model "claude-sonnet-4-20250514"
    max_tokens 1024
  }
}

enum ClaimPriority {
  LOW
  MEDIUM @alias("standard")
  HIGH
  URGENT @alias("asap") @alias("drop everything")
}

enum DispositionAction {
  CREDIT
  REPLACE
  INSPECT
}

class ClaimLine {
  sku string @ibmi.varchar(32) @assert({{ this != "" }})
  qty int @assert({{ this >= 1 }})
  unit_price float @ibmi.packed(11, 2)
  // 'select' is an ILE RPG opcode; baml_ibmi emits `dcl-subf select ...;` so
  // qualified RPG code (`claim.lines(1).select`) keeps the exact BAML name!
  select DispositionAction
}

class FreightClaim {
  claim_id int @alias("id") @assert({{ this >= 1 }})
  customer_code string @ibmi.varchar(16)
  net_adjustment float @alias("total_adjustment") @ibmi.packed(13, 2)
  expedite bool
  priority ClaimPriority
  adjuster_notes string? @ibmi.varchar(160)
  lines ClaimLine[] @alias("line_items") @ibmi.dim(10)
}

function ExtractFreightClaim(order_no: int, raw_email: string) -> FreightClaim {
  client ClaudeSonnet
  prompt #"
    Extract the freight damage claim for ERP Order #{{ order_no }} ($USD).
    Customer message:
    {{ raw_email }}

    {{ ctx.output_format }}
  "#
}

function ClassifyPriority(note: string) -> ClaimPriority {
  client ClaudeSonnet
  prompt #"
    Classify urgency of this warehouse operator note:
    {{ note }}

    {{ ctx.output_format }}
  "#
}
