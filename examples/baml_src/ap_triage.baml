client<llm> LocalOllama {
  provider ollama
  options {
    base_url "http://10.0.0.50:11434/api/generate"
    model "qwen2.5:14b"
  }
}

class VendorInvoice {
  invoice_no string @ibmi.varchar(24)
  vendor_id string @ibmi.varchar(12)
  amount_due float @ibmi.packed(13, 2)
  po_ref string? @ibmi.varchar(24)
}

class CreditMemo {
  memo_no string @ibmi.varchar(24)
  orig_invoice string? @ibmi.varchar(24)
  credit_amount float @ibmi.packed(13, 2)
  reason string @ibmi.varchar(120)
}

type ApDocument = VendorInvoice | CreditMemo

function TriageApDoc(doc_text: string) -> ApDocument {
  client LocalOllama
  prompt #"
    Determine whether this accounts-payable document is a VendorInvoice or CreditMemo
    and extract its fields:
    {{ doc_text }}

    {{ ctx.output_format }}
  "#
}
