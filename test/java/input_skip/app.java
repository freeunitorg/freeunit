import java.io.ByteArrayOutputStream;
import java.io.IOException;

import javax.servlet.ServletException;
import javax.servlet.ServletInputStream;
import javax.servlet.annotation.WebServlet;
import javax.servlet.http.HttpServlet;
import javax.servlet.http.HttpServletRequest;
import javax.servlet.http.HttpServletResponse;

/*
 * Skips "X-Skip" bytes of the body and echoes the rest.  "X-Skipped" is the
 * value that ServletInputStream.skip() returned.
 */
@WebServlet("/")
public class app extends HttpServlet
{
    @Override
    public void doPost(HttpServletRequest request, HttpServletResponse response)
        throws IOException, ServletException
    {
        ServletInputStream in = request.getInputStream();
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        byte[] buf = new byte[64];
        int n;

        long skipped = in.skip(Long.parseLong(request.getHeader("X-Skip")));

        while ((n = in.read(buf, 0, buf.length)) > 0) {
            out.write(buf, 0, n);
        }

        response.addHeader("X-Skipped", Long.toString(skipped));
        response.getOutputStream().write(out.toByteArray());
    }
}
