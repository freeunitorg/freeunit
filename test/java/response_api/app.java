
import java.io.IOException;
import java.io.PrintWriter;
import java.util.Collection;

import javax.servlet.ServletException;
import javax.servlet.annotation.WebServlet;
import javax.servlet.http.HttpServlet;
import javax.servlet.http.HttpServletRequest;
import javax.servlet.http.HttpServletResponse;

@WebServlet("/")
public class app extends HttpServlet
{
    @Override
    public void doGet(HttpServletRequest request, HttpServletResponse response)
        throws IOException, ServletException
    {
        String path = request.getServletPath();

        if (path.equals("/contains")) {
            contains(response);
            return;
        }

        if (path.equals("/names")) {
            names(response);
            return;
        }

        if (path.equals("/names/dup")) {
            response.addHeader("X-D", "1");
            response.addHeader("X-D", "2");
            response.setHeader("X-Names", String.join(",",
                               response.getHeaderNames()));
            return;
        }

        if (path.equals("/get")) {
            get(response);
            return;
        }

        if (path.equals("/set")) {
            set(response);
            return;
        }

        if (path.equals("/add")) {
            add(response);
            return;
        }

        if (path.equals("/int")) {
            intHeader(response);
            return;
        }

        if (path.equals("/status")) {
            status(response);
            return;
        }

        if (path.equals("/error/404")) {
            response.sendError(404);
            return;
        }

        if (path.equals("/error/msg")) {
            response.sendError(503, "Maintenance");
            return;
        }

        if (path.equals("/error/after-commit")) {
            response.getOutputStream().write('x');
            response.flushBuffer();

            try {
                response.sendError(500);
                response.getOutputStream().write('N');

            } catch (IllegalStateException e) {
                response.getOutputStream().write('E');
            }
            return;
        }

        if (path.startsWith("/redirect/")) {
            redirect(path, response);
            return;
        }

        if (path.equals("/ctype/committed")) {
            response.setContentType("text/plain; charset=utf-8");
            response.getOutputStream().write('a');
            response.flushBuffer();

            /* After the commit the encoding must not change. */
            response.setCharacterEncoding("windows-1251");

            byte[] enc = response.getCharacterEncoding().getBytes();
            response.getOutputStream().write(enc);
            return;
        }

        if (path.startsWith("/ctype/")) {
            contentType(path, response);
            return;
        }

        if (path.equals("/write/high")) {
            response.getOutputStream().write(0xe9);
            /* Only the low 8 bits are written: this is 0xe9 too. */
            response.getOutputStream().write(0x1e9);
            response.getOutputStream().write('x');
            response.getOutputStream().flush();
            return;
        }

        if (path.startsWith("/buffer/")) {
            buffer(path, response);
            return;
        }

        if (path.equals("/committed")) {
            committed(response);
            return;
        }

        if (path.equals("/write/default")) {
            writeBytes(response, 40);
            return;
        }

        if (path.equals("/write/buffered")) {
            response.setBufferSize(16);
            writeBytes(response, 100);
            return;
        }

        response.sendError(404);
    }


    private static void contains(HttpServletResponse response)
    {
        response.setHeader("X-Before", String.valueOf(
                           response.containsHeader("X-C")));

        response.addHeader("X-C", "v1");

        response.setHeader("X-After", String.valueOf(
                           response.containsHeader("X-C")));
        response.setHeader("X-Case", String.valueOf(
                           response.containsHeader("x-c")));
        response.setHeader("X-Missing", String.valueOf(
                           response.containsHeader("X-Missing")));

        response.setContentType("text/plain");
        response.setHeader("X-Type", String.valueOf(
                           response.containsHeader("Content-Type")));
    }


    private static void names(HttpServletResponse response)
    {
        response.addHeader("X-N1", "a");
        response.setHeader("X-N2", "b");
        response.setIntHeader("X-N3", 3);
        response.setContentType("text/plain");

        Collection<String> names = response.getHeaderNames();

        response.setHeader("X-Names", String.join(",", names));
    }


    private static void get(HttpServletResponse response)
    {
        /* No header has been set yet. */
        String absent = response.getHeader("X-Absent");

        response.setHeader("X-Absent-Null", String.valueOf(absent == null));

        response.addHeader("X-G", "one");
        response.addHeader("X-G", "two");

        /* Other headers exist now. */
        String absent2 = response.getHeader("X-Absent");

        response.setHeader("X-Absent-Null-Set", String.valueOf(
                           absent2 == null));

        response.setHeader("X-Get", response.getHeader("x-g"));
    }


    private static void set(HttpServletResponse response)
    {
        response.addHeader("X-S1", "a-long-first-value");
        response.setHeader("X-S1", "short");
        response.setHeader("X-S1-Get", response.getHeader("X-S1"));

        response.addHeader("X-S2", "a");
        response.setHeader("X-S2", "a-much-longer-replacement-value");
        response.setHeader("X-S2-Get", response.getHeader("X-S2"));

        response.addHeader("X-S3", "a");
        response.addHeader("X-S3", "b");
        response.setHeader("X-S3", "c");
        response.setHeader("X-S3-Get", response.getHeader("X-S3"));
    }


    private static void add(HttpServletResponse response)
    {
        response.addHeader("X-A", "1");
        response.addHeader("X-A", "2");

        response.addIntHeader("X-AI", 7);
        response.addIntHeader("X-AI", -8);

        /* Content-Type goes through setContentType(): charset is added. */
        response.addHeader("Content-Type", "text/csv");
    }


    private static void intHeader(HttpServletResponse response)
    {
        response.setIntHeader("X-I", 42);
        response.setIntHeader("X-I-Neg", -7);
        response.setIntHeader("X-I-Max", Integer.MAX_VALUE);

        response.addHeader("X-I-Replace", "text");
        response.setIntHeader("X-I-Replace", 5);

        response.setHeader("X-I-Get", response.getHeader("X-I"));
    }


    private static void status(HttpServletResponse response)
    {
        response.setHeader("X-Default-Status",
                           String.valueOf(response.getStatus()));

        response.setStatus(418);

        response.setHeader("X-Status-Get",
                           String.valueOf(response.getStatus()));
    }


    private static void redirect(String path, HttpServletResponse response)
        throws IOException
    {
        if (path.equals("/redirect/dir/page")) {
            response.sendRedirect("sibling?x=1");

        } else if (path.equals("/redirect/root")) {
            response.sendRedirect("/target?y=2");

        } else if (path.equals("/redirect/external")) {
            response.sendRedirect("http://example.com/page");

        } else {
            response.sendError(404);
            return;
        }

        /* Ignored by the committed response: not on the wire. */
        response.setHeader("X-After", "1");

        response.getOutputStream().write(
            response.isCommitted() ? 'T' : 'F');
    }


    private static void contentType(String path, HttpServletResponse response)
        throws IOException
    {
        if (path.equals("/ctype/explicit")) {
            response.setContentType("text/plain; charset=UTF-8");
            response.setHeader("X-Type-Get", response.getContentType());
            response.setHeader("X-Enc-Get", response.getCharacterEncoding());

        } else if (path.equals("/ctype/default")) {
            response.setContentType("text/html");

        } else if (path.equals("/ctype/replace")) {
            response.setContentType("text/html");
            response.setContentType("text/plain");

        } else if (path.equals("/ctype/null")) {
            response.setContentType("text/html");
            response.setContentType(null);
            response.setHeader("X-Null-Get", String.valueOf(
                               response.getContentType() == null));

        } else if (path.equals("/ctype/charset")) {
            response.setContentType("text/plain");
            response.setCharacterEncoding("windows-1251");
            response.setHeader("X-Enc-Get", response.getCharacterEncoding());

        } else if (path.equals("/ctype/writer")) {
            response.setContentType("text/plain; charset=utf-8");

            PrintWriter out = response.getWriter();

            response.setCharacterEncoding("windows-1251");
            response.setHeader("X-Enc-Get", response.getCharacterEncoding());

            out.print("\u00e9");
            out.flush();

        } else {
            response.sendError(404);
        }
    }


    private static void buffer(String path, HttpServletResponse response)
        throws IOException
    {
        if (path.equals("/buffer/size")) {
            response.setBufferSize(8192);
            response.setHeader("X-Buf1", String.valueOf(
                               response.getBufferSize()));

            response.setBufferSize(4096);
            response.setHeader("X-Buf2", String.valueOf(
                               response.getBufferSize()));

        } else if (path.equals("/buffer/after-write")) {
            response.setBufferSize(100);
            response.getOutputStream().write('a');

            boolean thrown = false;

            try {
                response.setBufferSize(200);

            } catch (IllegalStateException e) {
                thrown = true;
            }

            response.setHeader("X-Buf-After", String.valueOf(
                               response.getBufferSize()));
            response.getOutputStream().write(thrown ? 'E' : 'N');

        } else if (path.equals("/buffer/reset")) {
            response.setBufferSize(100);
            response.setStatus(418);
            response.setHeader("X-Keep", "yes");
            response.getOutputStream().write('a');
            response.getOutputStream().write('a');

            response.resetBuffer();

            response.getOutputStream().write('b');

        } else if (path.equals("/buffer/reset-all")) {
            response.setBufferSize(100);
            response.setStatus(410);
            response.setHeader("X-R", "gone");
            response.setContentType("text/plain");
            response.getOutputStream().write('a');

            response.reset();

            response.setHeader("X-R2", "yes");
            response.getOutputStream().write('o');
            response.getOutputStream().write('k');

        } else {
            response.sendError(404);
        }
    }


    private static void committed(HttpServletResponse response)
        throws IOException
    {
        response.setBufferSize(100);
        response.getOutputStream().write('a');

        response.setHeader("X-Buffered", String.valueOf(
                           response.isCommitted()));

        response.flushBuffer();

        response.setStatus(500);
        response.setHeader("X-Late", "1");

        response.getOutputStream().write(
            response.isCommitted() ? 'T' : 'F');
    }


    private static void writeBytes(HttpServletResponse response, int count)
        throws IOException
    {
        int i;

        javax.servlet.ServletOutputStream out = response.getOutputStream();

        for (i = 0; i < count; i++) {
            out.write('A' + i % 26);
        }

        /* Only the low 8 bits of the int are written. */
        out.write(0x141);
        out.write(0x162);

        out.flush();
    }
}
