"""The batch order shared by the stability supervisor and its local dashboard."""


def batch_plan(number, android_enabled, android_has_run, edge_minutes=30):
    android = android_enabled and number % 2 == 0
    incoming = (number - 1) // (2 if android_enabled else 1) % 2
    client = 'android' if android else 'edge'
    return dict(number=number, client=client,
                direction=client if incoming else 'device',
                hold_seconds=(1800 if android_has_run else 15) if android else round(edge_minutes * 60, 3),
                short_cases=None if android else 16)
