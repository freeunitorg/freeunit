
import java.io.IOException;

import javax.servlet.ServletException;
import javax.servlet.annotation.WebServlet;
import javax.servlet.http.HttpServlet;
import javax.servlet.http.HttpServletRequest;
import javax.servlet.http.HttpServletResponse;

@WebServlet("/")
public class app extends HttpServlet
{
    private static int recurse(int depth)
    {
        return depth == 0 ? 0 : 1 + recurse(depth - 1);
    }

    @Override
    public void doGet(HttpServletRequest request, HttpServletResponse response)
        throws IOException, ServletException
    {
        int delay = 0;

        String x_delay = request.getHeader("X-Delay");
        if (x_delay != null) {
            delay = Integer.parseInt(x_delay);
        }

        String x_depth = request.getHeader("X-Depth");
        if (x_depth != null) {
            recurse(Integer.parseInt(x_depth));
        }

        try {
            Thread.sleep(delay * 1000);
        } catch (InterruptedException ex) {
            ex.printStackTrace();
        }

        response.addHeader("X-Thread", "" + Thread.currentThread().getId());
    }
}
