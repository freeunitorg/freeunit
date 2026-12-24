use File::Temp;

my $app = sub {
    my ($environ) = @_;

    my $io = File::Temp::tempfile();

    print $io 'x' x $environ->{'HTTP_X_LENGTH'};
    seek $io, 0, 0;

    return ['200', [], $io];
};
