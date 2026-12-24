
import java.io.IOException;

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
        /* The new value fits in the place of an old one. */
        response.addHeader("X-Short", "1");
        response.addHeader("X-Short", "2");
        response.setHeader("X-Short", "3");

        /* The new value is longer than each old one. */
        response.addHeader("X-Long", "1");
        response.addHeader("X-Long", "2");
        response.addHeader("X-Apart", "1");
        response.setHeader("X-Long", "33");
        response.addHeader("X-Apart", "2");

        /* One name in two spellings, with another header between them. */
        response.addHeader("X-Case", "1");
        response.addHeader("X-Between", "1");
        response.addHeader("x-case", "2");

        String[] names = { "X-Short", "X-Long", "X-Apart", "X-Removed" };

        response.addHeader("X-Removed", "1");
        response.setHeader("X-Removed", null);

        String all = String.join(",", response.getHeaderNames());

        String[] values = new String[names.length];

        for (int i = 0; i < names.length; i++) {
            values[i] = String.join(",", response.getHeaders(names[i]));
        }

        for (int i = 0; i < names.length; i++) {
            response.addHeader("Values-" + names[i], values[i]);
        }

        response.addHeader("Names", all);
    }
}
