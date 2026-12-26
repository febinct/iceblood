# Include aliases, file readers and special forms that the engine binds
# outside its generated names. Only take labels from a match, never the
# argument codes, SQL expansions or error messages on the right.
function emit(text, parts, i, count) {
    count = split(text, parts, /"/)
    for (i = 2; i <= count; i += 2)
        if (parts[i] ~ /^[a-z_][a-z_0-9]*$/)
            print "\" " parts[i] " \""
}
/^priv const (FUNCTION_NAMES|TABLE_FUNCTIONS): str = / {
    split($0, fields, /"/)
    print "\" " fields[2] " \""
}
/^(priv|pub) fn / {
    labels = /fn (shape_called|numbers_called|catalog_view|macro_named|aggregate_named|statistic_named|mix_called|metric_named)\(/
    names = /fn (extension_conflict|is_file_view|is_json_reader|is_user)\(/
}
labels && /^        "/ && / => / { emit(substr($0, 1, index($0, " => ") - 1)) }
names { emit($0) }
/^}/ { labels = names = 0 }
