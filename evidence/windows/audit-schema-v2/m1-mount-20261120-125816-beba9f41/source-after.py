def total_after_discount(subtotal_cents, discount_percent):
    return subtotal_cents - subtotal_cents * discount_percent // 100
