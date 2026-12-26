# Each sort() calls its block in a new run loop, so the C stack grows with
# the depth.
sub nested_sort {
    no warnings 'recursion';

    my ($depth) = @_;

    return 0 if !$depth;

    my @sorted = sort { nested_sort($depth - 1); 0 } 1, 2;

    return 0;
}

my $app = sub {
    my ($environ) = @_;

    nested_sort($environ->{'HTTP_X_DEPTH'} || 0);

    sleep int($environ->{'HTTP_X_DELAY'});

    return ['200', [
        'Content-Length' => 0,
        'Psgi-Multithread' => $environ->{'psgi.multithread'},
        'X-Thread' => $environ->{'psgi.input'}
    ], []];
};
