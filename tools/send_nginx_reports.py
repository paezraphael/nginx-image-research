#!/usr/bin/env python3
"""Send the two nginx image_filter submissions to nginx-devel@nginx.org.

Credentials are read from environment variables — never hardcode them:

    export SMTP_HOST=smtp.gmail.com          # default
    export SMTP_PORT=465                     # default (SSL); use 587 for STARTTLS
    export SMTP_USER=you@gmail.com
    export SMTP_PASS='your-app-password'     # Gmail: use an App Password
    export MAIL_FROM='Raphael Paez <you@gmail.com>'   # optional override

Usage:
    python3 tools/send_nginx_reports.py --dry-run     # print, do not send
    python3 tools/send_nginx_reports.py --send 1      # send submission 1 only
    python3 tools/send_nginx_reports.py --send 2      # send submission 2 only
    python3 tools/send_nginx_reports.py               # send both

The submission bodies are extracted from docs/reports/submission-emails.md,
so edits to that file are reflected here automatically.
"""

import argparse
import os
import re
import smtplib
import sys
from email.message import EmailMessage
from email.utils import formatdate, make_msgid
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SUBMISSIONS_FILE = REPO / "docs" / "reports" / "submission-emails.md"
DESTINATION = "nginx-devel@nginx.org"


def parse_submissions(path):
    """Extract the two plain-text bodies inside ```text fences."""
    text = path.read_text()
    bodies = re.findall(r"```text\n(.*?)```", text, re.S)
    subjects = re.findall(r"\*\*Subject:\*\*\s*(.+)", text)
    if len(bodies) < 2 or len(subjects) < 2:
        raise SystemExit(f"could not parse 2 submissions from {path}")
    return [
        {"subject": subjects[0].strip(), "body": bodies[0].strip() + "\n"},
        {"subject": subjects[1].strip(), "body": bodies[1].strip() + "\n"},
    ]


def build_message(sub, mail_from):
    msg = EmailMessage()
    msg["From"] = mail_from
    msg["To"] = DESTINATION
    msg["Subject"] = sub["subject"]
    msg["Date"] = formatdate(localtime=True)
    msg["Message-ID"] = make_msgid("nginx-image-research")
    msg.set_content(sub["body"])
    return msg


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dry-run", action="store_true",
                    help="print messages instead of sending")
    ap.add_argument("--send", type=int, choices=[1, 2],
                    help="send only submission 1 or 2")
    args = ap.parse_args()

    subs = parse_submissions(SUBMISSIONS_FILE)
    if args.send:
        subs = [subs[args.send - 1]]

    host = os.environ.get("SMTP_HOST", "smtp.gmail.com")
    port = int(os.environ.get("SMTP_PORT", "465"))
    user = os.environ.get("SMTP_USER")
    password = os.environ.get("SMTP_PASS")
    mail_from = os.environ.get("MAIL_FROM") or (user and f"Raphael Paez <{user}>")

    if args.dry_run:
        for sub in subs:
            msg = build_message(sub, mail_from or "Raphael Paez <unset>")
            print("=" * 70)
            print(msg.as_string())
        print("=" * 70)
        print(f"dry-run: {len(subs)} message(s) would go to {DESTINATION} via {host}:{port}")
        return

    if not user or not password:
        raise SystemExit(
            "missing credentials: set SMTP_USER and SMTP_PASS "
            "(for Gmail use an App Password, not the account password)"
        )

    if port == 465:
        smtp = smtplib.SMTP_SSL(host, port, timeout=30)
    else:
        smtp = smtplib.SMTP(host, port, timeout=30)
        smtp.starttls()

    try:
        smtp.login(user, password)
        for sub in subs:
            msg = build_message(sub, mail_from)
            smtp.send_message(msg)
            print(f"sent: {sub['subject']}")
    finally:
        smtp.quit()


if __name__ == "__main__":
    main()
