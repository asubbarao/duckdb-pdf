#!/bin/bash
# Compares what two builds say about many PDFs, to show that a change of the code changes no answer:
#   scripts/compare_builds.sh <old duckdb> <new duckdb> <PDF>...
# Prints each answer that differs. Files without identifiers, and OCR that runs into the time limit, can differ anyway.
set -u
old=$(realpath "$1") new=$(realpath "$2")
shift 2
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

ask() { # <duckdb> <PDF> <answers>
	local dir
	dir=$(mktemp -d -p "$work")
	cp "$2" "$dir/in.pdf"
	{
		echo "SET threads = 1; SET max_execution_time = 60000;"
		for grain in page line element table chunk; do
			echo "SELECT '$grain', md5(string_agg(t::VARCHAR, '|')) FROM read_pdf('in.pdf', grain := '$grain') t;"
		done
		for kind in outline annotations form_fields fonts images destinations pages changes revisions signatures attachments structure; do
			echo "SELECT '$kind', md5(string_agg(t::VARCHAR, '|')) FROM pdf_objects('in.pdf', kind := '$kind') t;"
		done
		cat <<-'SQL'
			SELECT 'words', md5(string_agg(t::VARCHAR, '|')) FROM read_pdf_words('in.pdf') t;
			SELECT 'info', md5(string_agg(t::VARCHAR, '|')) FROM pdf_info('in.pdf') t;
			SELECT 'check', md5(string_agg(t::VARCHAR, '|')) FROM pdf_check('in.pdf', standard := 'pdfa-2b') t;
			SELECT 'markdown', md5(pdf_text('in.pdf', {format: 'markdown'}));
			SELECT 'physical', md5(pdf_text('in.pdf', {layout: 'physical'}));
			SELECT 'picture', md5(pdf_render('in.pdf', 1, {dpi: 40})::VARCHAR);
			SELECT pdf_merge(['in.pdf', 'in.pdf'], 'merged.pdf');
			SELECT 'merged', md5(pdf_text('merged.pdf'));
			SELECT 'redacted', method FROM pdf_redact('in.pdf', 'redacted.pdf', [{page: 1, x: 50, y: 50, w: 200, h: 200}]);
			SELECT 'redacted', md5(pdf_render('redacted.pdf', 1, {dpi: 40})::VARCHAR);
		SQL
	} >"$dir/ask.sql"
	(cd "$dir" && "$1" -unsigned -csv -noheader <ask.sql >"$3" 2>&1)
	rm -rf "$dir"
}

for pdf in "$@"; do
	ask "$old" "$pdf" "$work/old" &
	ask "$new" "$pdf" "$work/new" &
	wait
	diff "$work/old" "$work/new" >"$work/diff" || sed "s|^|$pdf: |" "$work/diff"
done
