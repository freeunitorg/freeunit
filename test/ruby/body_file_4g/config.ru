require 'tempfile'

class SparseFile
    def initialize
        @file = Tempfile.new('body')
        @file.truncate(4 * 1024 * 1024 * 1024)
    end

    def to_path
        @file.path
    end

    def each
    end

    def close
        @file.close!
    end
end

app = Proc.new do |env|
    ['200', {}, SparseFile.new]
end

run app
