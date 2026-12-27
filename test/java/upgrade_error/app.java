import java.io.IOException;

import javax.servlet.ServletException;
import javax.servlet.annotation.WebServlet;
import javax.servlet.http.HttpServlet;
import javax.servlet.http.HttpServletRequest;
import javax.servlet.http.HttpServletResponse;
import javax.servlet.http.HttpUpgradeHandler;
import javax.servlet.http.WebConnection;

/*
 * "/error" upgrades the connection and then fails, "/upgrade" only upgrades it
 * and has no WebSocket session, any other path is a plain request.
 */
@WebServlet("/")
public class app extends HttpServlet
{
    public static class Handler implements HttpUpgradeHandler
    {
        @Override
        public void init(WebConnection connection) {}

        @Override
        public void destroy() {}
    }

    @Override
    public void doGet(HttpServletRequest request, HttpServletResponse response)
        throws IOException, ServletException
    {
        String uri = request.getRequestURI();

        if (uri.equals("/error")) {
            request.upgrade(Handler.class);

            throw new ServletException("after upgrade");
        }

        if (uri.equals("/upgrade")) {
            request.upgrade(Handler.class);
        }
    }
}
